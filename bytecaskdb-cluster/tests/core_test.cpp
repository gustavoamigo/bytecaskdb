// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Single rules of the protocol core (src/core.cppm). core_simulation_test.cpp runs
// whole clusters.

#include <bytecask_cluster.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

import bytecask.cluster.core;
import bytecask.cluster.term_record;
import bytecask.cluster.wire;

using namespace bytecask::cluster;
using namespace std::chrono_literals;
using bytecask::ChangeHeader;
using bytecask::ChangeMarker;
using bytecask::DataEntryView;
using bytecask::EntryType;
using bytecask::Mode;
using Swapped = TermStore::Swapped;

namespace {

constexpr ChangeMarker kM1{1, 11};
constexpr ChangeMarker kM6{6, 66};
constexpr Time kStart{};

auto record(std::uint64_t term, std::string leader,
            std::map<std::uint64_t, ChangeMarker> markers) -> TermRecord {
  auto r = first_record("a", {"a", "b", "c"}, {});
  r.term = term;
  r.leader = std::move(leader);
  r.markers = std::move(markers);
  return r;
}

// Positions 1 to 5 under the marker of term 1.
auto upto5() -> Report { return {{5, {kM1}}, 0}; }
// And the marker of term 2 at 6.
auto upto6() -> Report { return {{6, {kM1, kM6}}, 0}; }

// Node "a", and the actions it has asked for and that nobody has taken yet.
struct Driven {
  Core core;
  Actions out;
  Time now{kStart};
  Ticket last{0};

  explicit Driven(std::optional<Report> held) : core{{.self = "a"}, held} {
    add(core.start(now));
  }
  void add(Actions more) {
    for (auto& a : more) out.push_back(std::move(a));
  }
  // Takes the oldest action of this kind.
  template <typename A>
  auto next() -> std::optional<A> {
    for (auto it = out.begin(); it != out.end(); ++it) {
      if (!std::holds_alternative<A>(*it)) continue;
      auto found = std::get<A>(std::move(*it));
      out.erase(it);
      return found;
    }
    return std::nullopt;
  }
  template <typename A>
  auto must() -> A {
    auto found = next<A>();
    REQUIRE(found.has_value());
    return std::move(*found);
  }

  void gets(TermRecord r) {
    (void)must<action::ReadRecord>();
    add(core.on_record(now, TermStore::Entry{std::move(r), "v"}));
  }
  void poll(TermRecord r) {
    now += CoreOptions{}.poll_interval;
    add(core.on_time(now));
    gets(std::move(r));
  }
  void wait_for_deadline() {
    now = core.next_deadline().value();
    add(core.on_time(now));
  }
  template <typename R>
  auto ask(std::string from, std::uint64_t term, R request) -> Ticket {
    add(core.on_request(now, ++last, std::move(from), {term, request}));
    return last;
  }
  template <typename R>
  auto reply_to(Ticket ticket) -> std::optional<wire::ReplyMessage<R>> {
    auto answer = next<action::Answer>();
    if (!answer) return std::nullopt;
    CHECK(answer->ticket == ticket);
    return std::get<wire::ReplyMessage<R>>(wire::decode_reply<R>(answer->reply));
  }
  template <typename R>
  auto refusal(Ticket ticket) -> std::optional<wire::Refusal> {
    const auto reply = reply_to<R>(ticket);
    if (!reply || !std::holds_alternative<wire::Refusal>(reply->body))
      return std::nullopt;
    return std::get<wire::Refusal>(reply->body);
  }

  // Leads term 2 with its marker at 6, and holds up to 6.
  void leads() {
    gets(record(2, "a", {{1, kM1}}));
    CHECK(must<action::SetMode>().mode == Mode::Leader);
    add(core.on_mode(now, upto6()));
    const auto swap = must<action::SwapRecord>();
    CHECK(swap.next == record(2, "a", {{1, kM1}, {2, kM6}}));
    add(core.on_swapped(now, Swapped::Yes));
    gets(swap.next);
    REQUIRE(core.leads());
  }

  // Follows b in `term`: the PULL under way.
  auto pulls(std::uint64_t term, const Report& held = upto5()) -> CallId {
    gets(record(term, "b", {{1, kM1}}));
    return pull(held);
  }
  auto pull(const Report& held = upto5()) -> CallId {
    add(core.on_report(now, must<action::ReadReport>().id, held));
    const auto sent = must<action::Send>();
    CHECK(sent.to == "b");
    CHECK(std::holds_alternative<wire::PullRequest>(
        wire::decode_request(sent.request).body));
    return sent.call;
  }
  template <typename R>
  void replies(CallId call, std::uint64_t term,
               std::variant<typename R::Reply, wire::Refusal> body) {
    const auto bytes = wire::encode(wire::ReplyMessage<R>{term, std::move(body)});
    add(core.on_reply(now, call, bytes));
  }
  void denied(CallId call, std::uint64_t term, wire::PullDenied why) {
    replies<wire::PullRequest>(call, term, wire::PullReply{why});
  }
  // After Forked: the REWIND_INFO under way.
  auto asks_rewind(const Report& held) -> CallId {
    add(core.on_report(now, must<action::ReadReport>().id, held));
    return must<action::Send>().call;
  }
};

auto pull_at(std::uint64_t sequence, ChangeMarker marker) -> wire::PullRequest {
  wire::PullRequest pull;
  pull.at = {sequence, marker};
  pull.max_bytes = 1000;
  const CoreOptions defaults;
  pull.max_key_bytes = defaults.limits.max_key_bytes;
  pull.max_value_bytes = defaults.limits.max_value_bytes;
  pull.max_plan_bytes = defaults.max_plan_bytes;
  return pull;
}

auto one_entry(std::uint64_t sequence) -> wire::Slice {
  wire::Slice slice{ChangeHeader{kM1, sequence - 1}};
  DataEntryView entry{};
  entry.sequence = sequence;
  entry.entry_type = EntryType::Put;
  slice.add(entry);
  return slice;
}

using Accepted = wire::PullAccepted;
using Denied = wire::PullDenied;

}  // namespace

TEST_CASE("Cluster core: the last position that two logs share") {
  const auto common = [](const Log& a, const Log& b) {
    CHECK(last_common(a, b) == last_common(b, a));
    return last_common(a, b);
  };
  CHECK(common(upto5(), upto5()) == Position{5, kM1});
  CHECK(common(upto5(), {3, {kM1}}) == Position{3, kM1});
  // One of them has a marker that the other lacks.
  CHECK(common(upto6(), {9, {kM1}}) == Position{5, kM1});
  CHECK(common({9, {kM1, {4, 44}}}, {9, {kM1, {7, 77}}}) ==
        Position{3, kM1});
  CHECK(common({3, {{1, 12}}}, {3, {kM1}}) == Position{0, {}});
  CHECK(common({0, {}}, upto5()) == Position{0, {}});
}

TEST_CASE("Cluster core: nothing is answered before the record is read") {
  Driven a{upto5()};
  const auto promise = a.ask("controller", 3, wire::PromiseRequest{});
  CHECK(!a.next<action::Answer>());
  SECTION("then the request meets the term it asked for") {
    a.gets(record(3, "", {{1, kM1}}));
    a.add(a.core.on_report(a.now, a.must<action::ReadReport>().id, upto5()));
    const auto reply = a.reply_to<wire::PromiseRequest>(promise);
    REQUIRE(reply);
    const auto& body = std::get<wire::PromiseReply>(reply->body);
    CHECK(reply->term == 3);
    CHECK(body.can_lead);
    CHECK(body.durable_sequence == 5);
    CHECK(body.markers == std::vector{kM1});
  }
  SECTION("a term that the record does not have yet is not adopted") {
    a.gets(record(2, "", {{1, kM1}}));
    CHECK(a.refusal<wire::PromiseRequest>(promise) == wire::Refusal::NotReady);
    CHECK(a.core.term() == 2);
  }
  SECTION("nor while the store is away") {
    (void)a.must<action::ReadRecord>();
    a.add(a.core.on_record(a.now, std::nullopt));
    CHECK(a.refusal<wire::PromiseRequest>(promise) == wire::Refusal::NotReady);
    CHECK(a.core.term() == 0);
  }
  SECTION("nor if there is no record") {
    (void)a.must<action::ReadRecord>();
    a.add(a.core.on_record(a.now, TermStore::Entry{}));
    CHECK(a.refusal<wire::PromiseRequest>(promise) == wire::Refusal::NotReady);
    CHECK(a.core.term() == 0);
    a.now += CoreOptions{}.poll_interval;
    a.add(a.core.on_time(a.now));
    CHECK(a.next<action::ReadRecord>());
  }
  SECTION("a request without a term is not answered") {
    (void)a.ask("b", 0, wire::ConfirmRequest{1});
    CHECK(a.must<action::Answer>().reply.empty());
  }
  SECTION("nor one that the peer has cancelled") {
    a.core.on_cancel(promise);
    a.gets(record(3, "", {{1, kM1}}));
    CHECK(!a.next<action::ReadReport>());
    CHECK(!a.next<action::Answer>());
  }
  SECTION("a later request of the same node takes its place") {
    const auto again = a.ask("controller", 3, wire::PromiseRequest{});
    const auto dropped = a.must<action::Answer>();
    CHECK(dropped.ticket == promise);
    CHECK(dropped.reply.empty());
    a.gets(record(4, "", {{1, kM1}}));
    CHECK(a.refusal<wire::PromiseRequest>(again) == wire::Refusal::HigherTerm);
  }
}

TEST_CASE("Cluster core: a record of a lower term is a store that is away") {
  Driven a{upto5()};
  a.gets(record(3, "b", {{1, kM1}}));
  a.poll(record(2, "a", {{1, kM1}}));
  CHECK(a.core.term() == 3);
  CHECK(a.core.leader() == "b");
  CHECK(!a.next<action::SetMode>());
}

TEST_CASE("Cluster core: requests of an earlier term are refused") {
  Driven a{upto6()};
  a.leads();
  CHECK(a.refusal<wire::PullRequest>(a.ask("b", 1, pull_at(6, kM6))) ==
        wire::Refusal::HigherTerm);
  CHECK(a.refusal<wire::ConfirmRequest>(
            a.ask("b", 1, wire::ConfirmRequest{7})) ==
        wire::Refusal::HigherTerm);
  const auto now = a.ask("b", 2, wire::ConfirmRequest{7});
  const auto reply = a.reply_to<wire::ConfirmRequest>(now);
  REQUIRE(reply);
  CHECK(std::get<wire::ConfirmReply>(reply->body).nonce == 7);
}

TEST_CASE("Cluster core: a leader registers its marker before it leads") {
  Driven a{upto5()};
  a.gets(record(2, "a", {{1, kM1}}));
  CHECK(a.must<action::SetMode>().mode == Mode::Leader);
  a.add(a.core.on_mode(a.now, upto6()));
  const auto swap = a.must<action::SwapRecord>();
  CHECK(a.core.role() == Role::Promoting);
  CHECK(a.refusal<wire::PullRequest>(a.ask("b", 2, pull_at(5, kM1))) ==
        wire::Refusal::NotLeading);

  SECTION("the same swap is sent again until its answer is known") {
    a.add(a.core.on_swapped(a.now, Swapped::Unknown));
    CHECK(!a.next<action::ReadRecord>());
    a.wait_for_deadline();
    const auto again = a.must<action::SwapRecord>();
    CHECK(again.version == swap.version);
    CHECK(again.next == swap.next);
    a.add(a.core.on_swapped(a.now, Swapped::No));
    a.gets(swap.next);
    CHECK(a.core.leads());
  }
  SECTION("another marker of this term ends it, and it never leads in it again") {
    a.add(a.core.on_swapped(a.now, Swapped::No));
    a.gets(record(2, "a", {{1, kM1}, {2, {6, 67}}}));
    CHECK(a.core.role() == Role::Following);
    CHECK(a.must<action::SetMode>().mode == Mode::Follower);
    a.add(a.core.on_mode(a.now, upto6()));
    a.poll(record(2, "a", {{1, kM1}}));
    CHECK(!a.next<action::SetMode>());
  }
}

TEST_CASE("Cluster core: a leader on its own commits its marker at once") {
  Driven a{upto5()};
  auto alone = record(2, "a", {{1, kM1}});
  alone.members = {"a"};
  a.gets(alone);
  CHECK(a.must<action::SetMode>().mode == Mode::Leader);
  a.add(a.core.on_mode(a.now, upto6()));
  const auto swap = a.must<action::SwapRecord>();
  a.add(a.core.on_swapped(a.now, Swapped::Yes));
  CHECK(!a.next<action::Show>());
  a.gets(swap.next);
  CHECK(a.core.committed() == 6);
  CHECK(a.must<action::Show>().sequence == 6);
}

TEST_CASE("Cluster core: a leader that was restarted does not lead again in its term") {
  Driven a{upto6()};
  a.gets(record(2, "a", {{1, kM1}, {2, kM6}}));
  CHECK(!a.next<action::SetMode>());
  CHECK(!a.core.leads());
  // In the next one it does.
  a.poll(record(3, "a", {{1, kM1}, {2, kM6}}));
  CHECK(a.must<action::SetMode>().mode == Mode::Leader);
}

TEST_CASE("Cluster core: a marker is registered after a read that is under way") {
  Driven a{upto5()};
  a.gets(record(2, "a", {{1, kM1}}));
  (void)a.must<action::SetMode>();
  a.now += CoreOptions{}.poll_interval;
  a.add(a.core.on_time(a.now));
  a.add(a.core.on_mode(a.now, upto6()));
  CHECK(!a.next<action::SwapRecord>());
  SECTION("that has an answer") { a.gets(record(2, "a", {{1, kM1}})); }
  SECTION("that fails") {
    (void)a.must<action::ReadRecord>();
    a.add(a.core.on_record(a.now, std::nullopt));
    a.gets(record(2, "a", {{1, kM1}}));
  }
  CHECK(a.must<action::SwapRecord>().next.markers.at(2) == kM6);
}

TEST_CASE("Cluster core: a leader keeps serving while the store is away") {
  Driven a{upto5()};
  a.leads();
  a.now += CoreOptions{}.poll_interval;
  a.add(a.core.on_time(a.now));
  (void)a.must<action::ReadRecord>();
  a.add(a.core.on_record(a.now, std::nullopt));
  CHECK(a.core.leads());
  (void)a.ask("b", 2, pull_at(6, kM6));
  CHECK(a.core.committed() == 6);
}

TEST_CASE("Cluster core: a leader that fails does not lead again in its term") {
  Driven a{upto5()};
  a.leads();
  a.add(a.core.on_engine_failed(a.now));
  CHECK(!a.core.leads());
  CHECK(a.must<action::SetMode>().mode == Mode::Follower);
  a.add(a.core.on_mode(a.now, upto6()));
  // It is not asked to lead while the engine is degraded.
  (void)a.must<action::Resume>();
  a.add(a.core.on_resumed(a.now, std::nullopt));
  const auto promise = a.ask("controller", 2, wire::PromiseRequest{});
  a.add(a.core.on_report(a.now, a.must<action::ReadReport>().id, upto6()));
  const auto reply = a.reply_to<wire::PromiseRequest>(promise);
  REQUIRE(reply);
  CHECK(!std::get<wire::PromiseReply>(reply->body).can_lead);

  const auto resume = [&] {
    a.wait_for_deadline();
    (void)a.must<action::Resume>();
    a.add(a.core.on_resumed(a.now, upto6()));
  };
  SECTION("in the next one it does, once the engine is well") {
    (void)a.ask("b", 3, wire::ConfirmRequest{1});
    a.gets(record(3, "a", {{1, kM1}, {2, kM6}}));
    CHECK(!a.next<action::SetMode>());
    resume();
    CHECK(a.must<action::SetMode>().mode == Mode::Leader);
  }
  SECTION("in the same one it does not") {
    resume();
    a.poll(record(2, "a", {{1, kM1}, {2, kM6}}));
    CHECK(!a.next<action::SetMode>());
  }
}

TEST_CASE("Cluster core: a promise waits until the engine follows") {
  Driven a{upto5()};
  a.leads();
  const auto promise = a.ask("controller", 3, wire::PromiseRequest{});
  a.gets(record(3, "", {{1, kM1}, {2, kM6}}));
  CHECK(a.must<action::SetMode>().mode == Mode::Follower);
  CHECK(!a.next<action::ReadReport>());
  CHECK(!a.next<action::Answer>());
  // A write that was under way is in the log by then.
  const Report after{{7, {kM1, kM6}}, 0};
  a.add(a.core.on_mode(a.now, after));
  a.add(a.core.on_report(a.now, a.must<action::ReadReport>().id, after));
  const auto reply = a.reply_to<wire::PromiseRequest>(promise);
  REQUIRE(reply);
  CHECK(std::get<wire::PromiseReply>(reply->body).durable_sequence == 7);
}

TEST_CASE("Cluster core: a pull of the next term is not refused for the last one") {
  Driven a{upto5()};
  a.leads();
  auto informed = pull_at(6, kM6);
  informed.last_committed = 6;
  const auto old = a.ask("b", 2, informed);
  const auto next = a.ask("c", 3, pull_at(6, kM6));
  a.gets(record(3, "b", {{1, kM1}, {2, kM6}}));
  CHECK(a.refusal<wire::PullRequest>(old) == wire::Refusal::HigherTerm);
  CHECK(a.refusal<wire::PullRequest>(next) == wire::Refusal::NotLeading);
}

TEST_CASE("Cluster core: a position below the leader's marker is not committed") {
  Driven a{upto5()};
  a.leads();
  // b holds all of the last term, which is a majority.
  const auto behind = a.ask("b", 2, pull_at(5, kM1));
  CHECK(a.core.committed() == 0);
  const auto read = a.must<action::ReadSlice>();
  CHECK(read.ticket == behind);
  CHECK(read.from == 5);
  a.add(a.core.on_slice(a.now, behind, one_entry(6)));
  CHECK(a.reply_to<wire::PullRequest>(behind));

  (void)a.ask("b", 2, pull_at(6, kM6));
  CHECK(a.core.committed() == 6);
  CHECK(a.must<action::Show>().sequence == 6);
}

TEST_CASE("Cluster core: what a leader answers to a pull") {
  Driven a{upto5()};
  a.leads();
  const auto denied = [&](const std::string& from, const wire::PullRequest& pull) {
    const auto reply = a.reply_to<wire::PullRequest>(a.ask(from, 2, pull));
    REQUIRE(reply);
    return std::get<Denied>(std::get<wire::PullReply>(reply->body));
  };
  SECTION("with nothing to send it waits, for poll_interval at most") {
    const auto pull = a.ask("b", 2, pull_at(6, kM6));
    // It does not know yet that 6 is committed.
    const auto first = a.reply_to<wire::PullRequest>(pull);
    REQUIRE(first);
    CHECK(std::get<Accepted>(std::get<wire::PullReply>(first->body)).committed == 6);

    auto informed = pull_at(6, kM6);
    informed.last_committed = 6;
    const auto waiting = a.ask("b", 2, informed);
    CHECK(!a.next<action::Answer>());
    a.now += CoreOptions{}.poll_interval;
    a.add(a.core.on_time(a.now));
    const auto empty = a.reply_to<wire::PullRequest>(waiting);
    REQUIRE(empty);
    CHECK(std::get<Accepted>(std::get<wire::PullReply>(empty->body)).slice.empty());
  }
  SECTION("the vacuum bound is the lowest position of the members") {
    CHECK(a.core.vacuum_bound() == 0);
    (void)a.ask("b", 2, pull_at(6, kM6));
    CHECK(a.core.vacuum_bound() == 0);
    (void)a.ask("c", 2, pull_at(4, kM1));
    CHECK(a.core.vacuum_bound() == 4);
  }
  SECTION("another history, or more than the leader has") {
    CHECK(denied("b", pull_at(6, {6, 67})) == Denied::Forked);
    CHECK(denied("b", pull_at(6, kM1)) == Denied::Forked);
    CHECK(denied("b", pull_at(7, kM6)) == Denied::Forked);
  }
  SECTION("below what the same node has reported") {
    (void)a.ask("b", 2, pull_at(5, kM1));
    CHECK(denied("b", pull_at(4, kM1)) == Denied::CopyNeeded);
  }
  SECTION("lower size limits") {
    auto key = pull_at(5, kM1);
    --key.max_key_bytes;
    CHECK(denied("b", key) == Denied::LimitsTooLow);
    auto value = pull_at(5, kM1);
    --value.max_value_bytes;
    CHECK(denied("b", value) == Denied::LimitsTooLow);
    auto plan = pull_at(5, kM1);
    --plan.max_plan_bytes;
    CHECK(denied("b", plan) == Denied::LimitsTooLow);
  }
  SECTION("a node that is no member") {
    CHECK(a.refusal<wire::PullRequest>(a.ask("d", 2, pull_at(5, kM1))) ==
          wire::Refusal::NotMember);
  }
}

TEST_CASE("Cluster core: what a node reported in an earlier term is not counted") {
  Driven a{upto5()};
  a.leads();
  auto five = record(2, "a", {{1, kM1}, {2, kM6}});
  five.members = {"a", "b", "c", "d", "e"};
  a.poll(five);
  a.add(a.core.on_durable(a.now, 9));
  (void)a.ask("b", 2, pull_at(9, kM6));
  (void)a.ask("c", 2, pull_at(6, kM6));
  CHECK(a.core.committed() == 6);

  // In term 3 b leads without the writes 7 to 9.
  const Report nine{{9, {kM1, kM6}}, 0};
  five.term = 3;
  five.leader = "b";
  a.poll(five);
  (void)a.must<action::SetMode>();
  a.add(a.core.on_mode(a.now, nine));
  a.denied(a.pull(nine), 3, Denied::Forked);
  a.replies<wire::RewindInfoRequest>(a.asks_rewind(nine), 3,
                                     wire::RewindInfoReply{{6, kM6}, true});
  (void)a.must<action::Rewind>();
  a.add(a.core.on_rewound(a.now, upto6()));

  // In term 4 a leads again, and only c has reported its marker.
  const ChangeMarker m7{7, 77};
  five.term = 4;
  five.leader = "a";
  a.poll(five);
  CHECK(a.must<action::SetMode>().mode == Mode::Leader);
  a.add(a.core.on_mode(a.now, Report{{7, {kM1, kM6, m7}}, 0}));
  const auto swap = a.must<action::SwapRecord>();
  a.add(a.core.on_swapped(a.now, Swapped::Yes));
  a.gets(swap.next);
  REQUIRE(a.core.leads());
  (void)a.ask("c", 4, pull_at(7, m7));
  CHECK(a.core.committed() == 6);
  (void)a.ask("d", 4, pull_at(7, m7));
  CHECK(a.core.committed() == 7);
}

TEST_CASE("Cluster core: a leader hears of a write from whatever sees it first") {
  Driven a{upto5()};
  a.leads();
  auto informed = pull_at(6, kM6);
  informed.last_committed = 6;
  const auto waiting = a.ask("b", 2, informed);
  CHECK(!a.next<action::Answer>());
  SECTION("the writer") { a.add(a.core.on_durable(a.now, 7)); }
  SECTION("a report") {
    (void)a.ask("controller", 2, wire::PromiseRequest{});
    a.add(a.core.on_report(a.now, a.must<action::ReadReport>().id,
                           {{7, {kM1, kM6}}, 0}));
  }
  CHECK(a.must<action::ReadSlice>().ticket == waiting);

  // The slice has more than the leader has heard of. Who holds it has not forked.
  a.add(a.core.on_slice(a.now, waiting, one_entry(8)));
  while (a.next<action::Answer>()) {
  }
  (void)a.ask("b", 2, pull_at(8, kM6));
  CHECK(a.core.committed() == 8);
}

TEST_CASE("Cluster core: a leader prunes the record once its marker is committed") {
  Driven a{upto5()};
  std::map<std::uint64_t, ChangeMarker> markers;
  for (std::uint64_t term = 1; term <= kMarkersKept; ++term)
    markers[term] = {1, term};
  const auto term = kMarkersKept + 1;
  a.gets(record(term, "a", markers));
  (void)a.must<action::SetMode>();
  a.add(a.core.on_mode(a.now, upto6()));
  const auto registered = a.must<action::SwapRecord>().next;
  a.add(a.core.on_swapped(a.now, Swapped::Yes));
  a.gets(registered);
  REQUIRE(a.core.leads());
  (void)a.ask("b", term, pull_at(5, kM1));
  CHECK(!a.next<action::SwapRecord>());
  (void)a.ask("b", term, pull_at(6, kM6));
  const auto pruned = a.must<action::SwapRecord>().next;
  CHECK(pruned.markers.size() == kMarkersKept);
  CHECK(pruned.markers.contains(term));
}

TEST_CASE("Cluster core: a leader says whether it can serve from the fork") {
  auto held = upto5();
  // Vacuum may have dropped entries up to 3 before this node was opened.
  held.vacuum_floor = 3;
  Driven a{held};
  a.leads();
  const auto ask = [&](const Log& other) {
    const auto reply = a.reply_to<wire::RewindInfoRequest>(
        a.ask("b", 2, wire::RewindInfoRequest{other.durable_sequence, other.markers}));
    REQUIRE(reply);
    return std::get<wire::RewindInfoReply>(reply->body);
  };
  const auto high = ask({9, {kM1, {4, 44}}});
  CHECK(high.common == Position{3, kM1});
  CHECK(high.can_serve);
  const auto low = ask({9, {kM1, {3, 33}}});
  CHECK(low.common == Position{2, kM1});
  CHECK(!low.can_serve);
  CHECK(a.refusal<wire::RewindInfoRequest>(
            a.ask("d", 2, wire::RewindInfoRequest{9, {kM1}})) ==
        wire::Refusal::NotMember);
  // Once both have reported 5, vacuum may drop up to there.
  (void)a.ask("b", 2, pull_at(5, kM1));
  (void)a.ask("c", 2, pull_at(5, kM1));
  while (a.next<action::Answer>()) {
  }
  CHECK(!ask({9, {kM1, {4, 44}}}).can_serve);
}

TEST_CASE("Cluster core: a leader cannot serve below what it followed another one to") {
  Driven a{upto5()};
  // The leader of term 2 lets it drop up to 4.
  a.replies<wire::PullRequest>(
      a.pulls(2), 2, wire::PullReply{Accepted{5, 4, 1, 1, {}}});
  (void)a.ask("controller", 3, wire::ConfirmRequest{1});
  a.gets(record(3, "a", {{1, kM1}}));
  CHECK(a.must<action::SetMode>().mode == Mode::Leader);
  a.add(a.core.on_mode(a.now, upto6()));
  const auto swap = a.must<action::SwapRecord>();
  a.add(a.core.on_swapped(a.now, Swapped::Yes));
  a.gets(swap.next);
  REQUIRE(a.core.leads());
  while (a.next<action::Answer>()) {
  }
  const auto can_serve = [&](ChangeMarker fork) {
    const auto reply = a.reply_to<wire::RewindInfoRequest>(
        a.ask("b", 3, wire::RewindInfoRequest{9, {kM1, fork}}));
    REQUIRE(reply);
    return std::get<wire::RewindInfoReply>(reply->body).can_serve;
  };
  CHECK(can_serve({5, 55}));
  CHECK(!can_serve({4, 44}));
}

TEST_CASE("Cluster core: a follower takes in a slice and shows what is committed") {
  Driven a{upto5()};
  const auto call = a.pulls(2);
  const auto accepted = [&](std::uint64_t committed, std::uint64_t marker) {
    a.replies<wire::PullRequest>(
        call, 2, wire::PullReply{Accepted{committed, 2, marker, 1, one_entry(6)}});
    return a.must<action::Ingest>().min_snapshot_sequence;
  };
  SECTION("what it holds already is shown at once") {
    CHECK(accepted(6, 6) == 6);
    CHECK(a.must<action::Show>().sequence == 5);
    // The rest counts once it is in the log.
    CHECK(a.core.committed() == 5);
    CHECK(a.core.vacuum_bound() == 0);
    a.add(a.core.on_ingested(a.now, upto6()));
    CHECK(a.core.committed() == 6);
    CHECK(a.core.vacuum_bound() == 2);
    CHECK(a.must<action::Show>().sequence == 6);
  }
  SECTION("a new leader knows of a position below its marker") {
    CHECK(accepted(7, 9) == 7);
    CHECK(a.must<action::Show>().sequence == 5);
    a.add(a.core.on_ingested(a.now, Report{{9, {kM1, {9, 99}}}, 0}));
    CHECK(a.must<action::Show>().sequence == 7);
  }
  SECTION("far behind it takes no snapshots that are never shown") {
    CHECK(accepted(1000, 1) == 1000);
    CHECK(a.must<action::Show>().sequence == 5);
    a.add(a.core.on_ingested(a.now, upto6()));
    CHECK(a.must<action::Show>().sequence == 6);
  }
  SECTION("nor if it knows of more than its leader") {
    // From the reply of term 2 it has learned that 20 is committed.
    (void)accepted(20, 1);
    a.add(a.core.on_ingested(a.now, upto6()));
    CHECK(a.core.committed() == 20);
    a.replies<wire::PullRequest>(
        a.pull(upto6()), 2,
        wire::PullReply{Accepted{10, 2, 1, 2, one_entry(7)}});
    CHECK(a.must<action::Ingest>().min_snapshot_sequence == 20);
  }
  SECTION("a leader that knows of none asks for snapshots from its marker on") {
    CHECK(accepted(0, 9) == 9);
    CHECK(!a.next<action::Show>());
  }
}

TEST_CASE("Cluster core: a slice that cannot be taken in is tried again later") {
  Driven a{upto5()};
  const auto call = a.pulls(2);
  a.replies<wire::PullRequest>(call, 2,
                               wire::PullReply{Accepted{5, 2, 6, 1, one_entry(6)}});
  (void)a.must<action::Ingest>();
  a.add(a.core.on_ingested(a.now, std::nullopt));
  (void)a.must<action::Resume>();
  a.add(a.core.on_resumed(a.now, upto5()));
  CHECK(!a.next<action::ReadReport>());
  CHECK(a.core.next_deadline().value() > a.now);
  a.wait_for_deadline();
  (void)a.pull();
}

TEST_CASE("Cluster core: nothing is shown of a slice that failed once it was written") {
  Driven a{upto5()};
  a.replies<wire::PullRequest>(
      a.pulls(2), 2, wire::PullReply{Accepted{5, 0, 1, 1, one_entry(6)}});
  CHECK(a.must<action::Show>().sequence == 5);
  (void)a.must<action::Ingest>();
  a.add(a.core.on_ingested(a.now, std::nullopt));
  // Two entries were written, and there is a snapshot of the second only.
  const Report seven{{7, {kM1}}, 0};
  (void)a.must<action::Resume>();
  a.add(a.core.on_resumed(a.now, seven));
  a.wait_for_deadline();
  a.replies<wire::PullRequest>(a.pull(seven), 2,
                               wire::PullReply{Accepted{6, 0, 1, 2, {}}});
  CHECK(a.core.committed() == 6);
  CHECK(!a.next<action::Show>());
  a.replies<wire::PullRequest>(a.pull(seven), 2,
                               wire::PullReply{Accepted{7, 0, 1, 3, {}}});
  CHECK(a.must<action::Show>().sequence == 7);
}

TEST_CASE("Cluster core: an engine that fails is asked again soon") {
  Driven a{upto5()};
  a.gets(record(2, "a", {{1, kM1}}));
  (void)a.must<action::SetMode>();
  a.add(a.core.on_mode(a.now, std::nullopt));
  CHECK(a.core.next_deadline().value() < a.now + CoreOptions{}.poll_interval);
  a.wait_for_deadline();
  CHECK(a.next<action::Resume>());
}

TEST_CASE("Cluster core: a new term ends what the last leader has said") {
  Driven a{upto5()};
  const auto call = a.pulls(2);
  const wire::PullReply accepted{Accepted{6, 6, 6, 1, one_entry(6)}};
  SECTION("its reply arrives late") {
    (void)a.ask("controller", 3, wire::PromiseRequest{});
    a.gets(record(3, "", {{1, kM1}}));
    a.replies<wire::PullRequest>(call, 2, accepted);
    CHECK(!a.next<action::Ingest>());
  }
  SECTION("its slice is being taken in") {
    a.replies<wire::PullRequest>(call, 2, accepted);
    (void)a.must<action::Ingest>();
    (void)a.ask("controller", 3, wire::PromiseRequest{});
    a.gets(record(3, "", {{1, kM1}}));
    a.add(a.core.on_ingested(a.now, upto6()));
    CHECK(a.core.committed() == 5);
    CHECK(a.core.vacuum_bound() == 0);
  }
  SECTION("the reply is of a term that this node has not read") {
    a.replies<wire::PullRequest>(call, 3, accepted);
    CHECK(!a.next<action::Ingest>());
  }
  SECTION("this node leads it, once the slice is in") {
    a.replies<wire::PullRequest>(call, 2, accepted);
    (void)a.must<action::Ingest>();
    (void)a.ask("controller", 3, wire::PromiseRequest{});
    a.gets(record(3, "a", {{1, kM1}}));
    CHECK(!a.next<action::SetMode>());
    a.add(a.core.on_ingested(a.now, upto6()));
    CHECK(a.must<action::SetMode>().mode == Mode::Leader);
  }
}

TEST_CASE("Cluster core: a forked follower rewinds to the last common position") {
  const Report forked{{8, {kM1, {6, 67}}}, 0};
  Driven a{forked};
  a.denied(a.pulls(2, forked), 2, Denied::Forked);
  const auto call = a.asks_rewind(forked);
  const wire::RewindInfoReply info{{5, kM1}, true};

  SECTION("and shows from the database that it has opened again") {
    a.replies<wire::RewindInfoRequest>(call, 2, info);
    CHECK(a.must<action::Rewind>().common == info.common);
    // No promise is made while the log is cut.
    const auto promise = a.ask("controller", 2, wire::PromiseRequest{});
    CHECK(!a.next<action::ReadReport>());
    a.add(a.core.on_rewound(a.now, upto5()));
    a.add(a.core.on_report(a.now, a.must<action::ReadReport>().id, upto5()));
    const auto reply = a.reply_to<wire::PromiseRequest>(promise);
    REQUIRE(reply);
    CHECK(std::get<wire::PromiseReply>(reply->body).durable_sequence == 5);
    a.replies<wire::PullRequest>(a.pull(), 2,
                                 wire::PullReply{Accepted{5, 0, 5, 1, {}}});
    CHECK(a.must<action::Show>().sequence == 5);
  }
  SECTION("and if that fails after the next term began, asks its leader") {
    a.replies<wire::RewindInfoRequest>(call, 2, info);
    (void)a.must<action::Rewind>();
    (void)a.ask("b", 3, wire::ConfirmRequest{1});
    a.gets(record(3, "b", {{1, kM1}}));
    a.add(a.core.on_rewound(a.now, std::nullopt));
    CHECK(a.core.halt() == Halt::None);
    (void)a.pull(forked);
  }
  SECTION("but not below what it shows") {
    a.core.on_shown(6);
    a.replies<wire::RewindInfoRequest>(call, 2, info);
    CHECK(!a.next<action::Rewind>());
    CHECK(a.core.halt() == Halt::CopyNeeded);
  }
  SECTION("nor if the leader cannot send what follows, until another one can") {
    a.replies<wire::RewindInfoRequest>(call, 2, wire::RewindInfoReply{{5, kM1}, false});
    CHECK(!a.next<action::Rewind>());
    CHECK(a.core.halt() == Halt::CopyNeeded);
    CHECK(!a.next<action::ReadReport>());
    a.poll(record(3, "b", {{1, kM1}}));
    CHECK(a.core.halt() == Halt::None);
    CHECK(a.next<action::ReadReport>());
  }
  SECTION("nor if its own database refuses") {
    a.replies<wire::RewindInfoRequest>(call, 2, info);
    (void)a.must<action::Rewind>();
    a.add(a.core.on_rewound(a.now, std::nullopt));
    CHECK(a.core.halt() == Halt::CopyNeeded);
    CHECK(!a.next<action::ReadReport>());
  }
}

TEST_CASE("Cluster core: the same position is shown again after a rewind") {
  const Report forked{{8, {kM1, {6, 67}}}, 0};
  Driven a{upto5()};
  a.replies<wire::PullRequest>(a.pulls(2), 2,
                               wire::PullReply{Accepted{5, 4, 5, 1, {}}});
  CHECK(a.must<action::Show>().sequence == 5);
  a.core.on_shown(5);
  CHECK(a.core.vacuum_bound() == 4);
  a.denied(a.pull(forked), 2, Denied::Forked);
  a.replies<wire::RewindInfoRequest>(a.asks_rewind(forked), 2,
                                     wire::RewindInfoReply{{5, kM1}, true});
  (void)a.must<action::Rewind>();
  a.add(a.core.on_rewound(a.now, upto5()));
  CHECK(a.core.vacuum_bound() == 0);
  a.replies<wire::PullRequest>(a.pull(), 2,
                               wire::PullReply{Accepted{5, 0, 5, 2, {}}});
  CHECK(a.must<action::Show>().sequence == 5);
}

TEST_CASE("Cluster core: a node stops pulling once it has no place in the cluster") {
  Driven a{upto5()};
  const auto call = a.pulls(2);
  SECTION("its limits are too low") {
    a.denied(call, 2, Denied::LimitsTooLow);
    CHECK(a.core.halt() == Halt::LimitsTooLow);
  }
  SECTION("it is no member, until the record lists it") {
    a.replies<wire::PullRequest>(call, 2, wire::Refusal::NotMember);
    CHECK(a.core.halt() == Halt::NotMember);
    auto without = record(2, "b", {{1, kM1}});
    without.members = {"b", "c"};
    a.gets(without);
    CHECK(a.core.halt() == Halt::NotMember);
    a.poll(record(2, "b", {{1, kM1}}));
    CHECK(a.core.halt() == Halt::None);
    CHECK(a.next<action::ReadReport>());
    return;
  }
  CHECK(!a.next<action::ReadReport>());
}

TEST_CASE("Cluster core: a lost pull is sent again") {
  Driven a{upto5()};
  const auto call = a.pulls(2);
  a.add(a.core.on_reply(a.now, call, std::nullopt));
  CHECK(!a.next<action::ReadReport>());
  a.gets(record(2, "b", {{1, kM1}}));
  a.wait_for_deadline();
  CHECK(a.pull() != call);
}

TEST_CASE("Cluster core: a node without a database makes no promise") {
  Driven a{std::nullopt};
  a.gets(record(2, "a", {{1, kM1}}));
  CHECK(!a.next<action::SetMode>());
  CHECK(a.refusal<wire::PromiseRequest>(
            a.ask("controller", 2, wire::PromiseRequest{})) ==
        wire::Refusal::NoData);
  CHECK(a.refusal<wire::ConfirmRequest>(
            a.ask("b", 2, wire::ConfirmRequest{1})) == wire::Refusal::NoData);
}

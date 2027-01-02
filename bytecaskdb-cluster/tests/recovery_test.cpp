// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// What `recover start` decides. First case by case, then on random clusters: a
// small model runs terms, forks, membership changes and recoveries on the record
// functions, loses disks and records, and looks for acknowledged commits in the
// log that is taken and in those of later leaders. It has no deletes and no vacuum:
// which nodes are held back and emptied is for the single cases.

#include "recovery.h"
#include "term_record.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <variant>
#include <vector>

using namespace bytecask;
using namespace bytecask::cluster;
using Why = RecoveryRefused::Why;
using Nodes = std::vector<std::string>;

namespace {

auto three() -> Nodes { return {"a", "b", "c"}; }
constexpr ChangeMarker kM1{1, 11};
constexpr ChangeMarker kM2{6, 22};
constexpr ChangeMarker kX{6, 99};  // never registered

// Term 2, led by b, and both markers registered.
auto record() -> TermRecord {
  auto r = first_record("a", three(), {});
  r.term = 2;
  r.leader = "b";
  r.markers = {{1, kM1}, {2, kM2}};
  return r;
}

auto with_record(std::map<std::string, Log> logs) -> RecoveryInput {
  RecoveryInput in;
  in.record = record();
  in.logs = std::move(logs);
  in.held_back.emplace();
  return in;
}

auto without_record(std::map<std::string, Log> logs, Nodes members = three(),
                    Nodes other = {}) -> RecoveryInput {
  RecoveryInput in;
  in.record = GoneRecord{.members = std::move(members),
                         .other = std::move(other),
                         .first_term = 100,
                         .first_node_number = 50};
  in.logs = std::move(logs);
  in.held_back.emplace();
  return in;
}

auto start_from(const RecoveryInput& in) -> StartFrom {
  const auto d = decide_recovery(in);
  if (const auto* r = std::get_if<RecoveryRefused>(&d)) FAIL(r->text);
  REQUIRE(std::holds_alternative<StartFrom>(d));
  return std::get<StartFrom>(d);
}

auto leader(const RecoveryInput& in) -> std::string {
  return start_from(in).next.leader;
}

// nullopt: it was not refused.
auto refused(const RecoveryInput& in) -> std::optional<Why> {
  const auto d = decide_recovery(in);
  const auto* r = std::get_if<RecoveryRefused>(&d);
  return r == nullptr ? std::nullopt : std::optional{r->why};
}

}  // namespace

TEST_CASE("Two logs agree up to the first marker that one of them lacks",
          "[cluster][recovery]") {
  CHECK(agreement({5, {kM1}}, {9, {kM1}}) == 5);
  CHECK(agreement({9, {kM1}}, {9, {kM1, kM2}}) == 5);
  CHECK(agreement({9, {kM1, kX}}, {9, {kM1, kM2}}) == 5);
  CHECK(agreement({9, {kM1, {8, 1}}}, {9, {kM1, kM2}}) == 5);
  CHECK(agreement({4, {kM1}}, {9, {kM1, kM2}}) == 4);
  CHECK(agreement({9, {}}, {9, {kM1}}) == 0);
  CHECK(agreement({9, {}}, {7, {}}) == 7);
}

TEST_CASE("Recovery writes no record if a majority holds the marker of its term",
          "[cluster][recovery]") {
  auto in = with_record({{"a", {9, {kM1}}}, {"b", {9, {kM1, kM2}}}, {"c", {6, {kM1, kM2}}}});
  const auto empties = [&]() -> Nodes {
    const auto d = decide_recovery(in);
    REQUIRE(std::holds_alternative<StartNodes>(d));
    return std::get<StartNodes>(d).empty_first;
  };
  CHECK(empties() == Nodes{});
  in.held_back = {"a"};
  CHECK(empties() == Nodes{"a"});
  in.held_back = {"a", "c"};
  CHECK(empties() == Nodes{"a"});
  in.logs.erase("a");  // its old directory may come back
  in.lost = {"a"};
  CHECK(empties() == Nodes{"a"});
  in.lost.clear();
  in.logs["a"] = {9, {kM1}};
  in.held_back = {"c"};
  in.held_back = {"c"};
  CHECK(empties() == Nodes{});
  in.held_back.emplace();
  // Not a member any more: it is not started.
  auto r = record();
  r.previous = {"a", "b", "c", "d"};
  in.record = r;
  in.held_back = {"d"};
  in.logs["d"] = {3, {kM1}};
  CHECK(empties() == Nodes{});
  in.held_back.emplace();
  in.logs.erase("a");
  CHECK(refused(in) == Why::NoReport);
  in.lost = {"a"};
  CHECK(empties() == Nodes{});
}

TEST_CASE("Recovery with a record takes the best log and raises the term",
          "[cluster][recovery]") {
  // Only b holds the marker of term 2. a is longer.
  auto in = with_record({{"a", {9, {kM1}}}, {"b", {6, {kM1, kM2}}}, {"c", {5, {kM1}}}});
  const auto out = start_from(in);
  CHECK(out.next == recovered(record(), "b"));
  CHECK(out.hold_back.empty());
  CHECK(!out.accepted_loss);

  SECTION("the best one cannot lead, and a majority is left without it") {
    in.cannot_lead = {"b"};
    CHECK(leader(in) == "a");
  }
  SECTION("the best one cannot lead, and no majority is left without it") {
    in.cannot_lead = {"b"};
    in.logs.erase("c");
    in.lost = {"c"};
    CHECK(refused(in) == Why::Undecided);
  }
  SECTION("one that ranks lower cannot lead, and still counts") {
    in.cannot_lead = {"a"};
    in.logs.erase("c");
    in.lost = {"c"};
    CHECK(leader(in) == "b");
  }
  SECTION("the best one is lost") {
    in.logs.erase("b");
    in.lost = {"b"};
    CHECK(leader(in) == "a");
  }
  SECTION("a majority is lost") {
    in.logs = {{"a", {9, {kM1}}}};
    in.lost = {"b", "c"};
    CHECK(refused(in) == Why::Undecided);
    in.accept_loss = "a";
    CHECK(start_from(in).accepted_loss);
    CHECK(leader(in) == "a");
  }
  SECTION("a node that is held back stays so, unless it is chosen") {
    in.held_back = {"c"};
    CHECK(start_from(in).hold_back == Nodes{"c"});
    CHECK(start_from(in).not_emptied == Nodes{"c"});
    in.held_back = {"b"};
    CHECK(start_from(in).hold_back.empty());
    CHECK(start_from(in).not_emptied == Nodes{"b"});
  }
}

TEST_CASE("Recovery with a record that ranks no log compares the logs",
          "[cluster][recovery]") {
  // The marker of c was never registered, and a and b go further together.
  auto in = with_record({{"a", {7, {{1, 5}}}}, {"b", {9, {{1, 5}}}}, {"c", {12, {{1, 5}, {4, 6}}}}});
  CHECK(leader(in) == "b");
  CHECK(start_from(in).next == recovered(record(), "b"));

  SECTION("those that can lead have no registered marker, and the best one cannot") {
    in.logs["b"] = {9, {{1, 5}, kM2}};
    CHECK(leader(in) == "b");
    in.cannot_lead = {"b"};
    CHECK(leader(in) == "a");
  }
  SECTION("the longest log is that of a node that was removed") {
    auto r = record();
    r.members = {"a", "b"};
    r.previous = three();
    in.record = r;
    in.logs["c"] = {12, {{1, 5}}};
    in.logs["a"] = {2, {{1, 5}}};
    CHECK(refused(in) == Why::Undecided);
    in.accept_loss = "c";
    CHECK(refused(in) == Why::Undecided);
    in.accept_loss = "b";
    CHECK(leader(in) == "b");
  }
}

TEST_CASE("Recovery without a record takes the longest log of the majority that "
          "agrees furthest",
          "[cluster][recovery]") {
  // c has a long tail of its own, and a and b the last commit.
  auto in = without_record({{"a", {8, {kM1, kM2}}}, {"b", {7, {kM1, kM2}}}, {"c", {20, {kM1}}}});
  const auto out = start_from(in);
  CHECK(out.next == first_record("a", three(), {.first_term = 100, .first_node_number = 50}));
  CHECK(out.hold_back.empty());
  CHECK(out.on_one_list.empty());

  SECTION("it cannot lead") {
    in.cannot_lead = {"a"};
    CHECK(leader(in) == "b");
    in.cannot_lead = {"a", "b"};
    CHECK(refused(in) == Why::Undecided);
  }
  SECTION("a log is missing, and the others differ") {
    in.logs.erase("b");
    in.lost = {"b"};
    CHECK(refused(in) == Why::Undecided);
    in.accept_loss = "c";
    CHECK(leader(in) == "c");
    CHECK(start_from(in).accepted_loss);
  }
  SECTION("a log is missing, and the others are on one history") {
    in.logs.erase("c");
    in.lost = {"c"};
    CHECK(leader(in) == "a");
    in.cannot_lead = {"b"};
    CHECK(leader(in) == "a");
    in.cannot_lead = {"a"};
    CHECK(refused(in) == Why::Undecided);
  }
  SECTION("no majority has data") {
    in.logs = {{"a", {8, {kM1, kM2}}}};
    in.lost = {"b", "c"};
    CHECK(refused(in) == Why::Undecided);
  }
}

TEST_CASE("Recovery without a record goes by the odd one of the two lists",
          "[cluster][recovery]") {
  const std::map<std::string, Log> logs{
      {"a", {8, {kM1}}}, {"b", {7, {kM1}}}, {"c", {9, {kM1}}}};
  for (const auto& in : {without_record(logs, three(), {"a", "b"}),
                         without_record(logs, {"a", "b"}, three())}) {
    // c is on one list only, and has the longest log.
    const auto out = start_from(in);
    CHECK(out.next.members == three());
    CHECK(out.next.leader == "c");
    CHECK(out.on_one_list == "c");
    CHECK(out.hold_back.empty());
    CHECK(out.not_emptied == Nodes{"c"});
  }
  auto in = without_record(logs, three(), {"a", "b"});
  in.logs["c"] = {5, {kM1}};
  CHECK(leader(in) == "a");
  CHECK(start_from(in).hold_back == Nodes{"c"});
  CHECK(start_from(in).on_one_list == "c");

  // c is not on the odd list: its log does not count, and it is not written.
  in = without_record({{"a", {8, {kM1}}}}, {"a"}, {"a", "c"});
  CHECK(start_from(in).next.members == Nodes{"a"});
  CHECK(start_from(in).on_one_list == "c");
  CHECK(start_from(in).hold_back.empty());

  // Only the other list has the log that is accepted.
  in = without_record({{"c", {8, {kM1}}}}, {"a"}, {"a", "c"});
  in.lost = {"a"};
  CHECK(refused(in) == Why::Undecided);
  in.accept_loss = "c";
  CHECK(start_from(in).next.members == Nodes{"a", "c"});
  CHECK(leader(in) == "c");
}

TEST_CASE("Recovery is refused while an input is missing or wrong",
          "[cluster][recovery]") {
  const std::map<std::string, Log> logs{
      {"a", {8, {kM1}}}, {"b", {7, {kM1}}}, {"c", {9, {kM1}}}};
  const auto good = without_record(logs);
  REQUIRE(!refused(good));
  const auto why = [&](const auto& change) {
    auto in = good;
    change(in, std::get<GoneRecord>(in.record));
    return refused(in);
  };
  CHECK(why([](auto& in, auto&) { in.held_back.reset(); }) == Why::Missing);
  CHECK(why([](auto&, auto& gone) { gone.members.clear(); }) == Why::Missing);
  CHECK(why([](auto&, auto& gone) { gone.other.reset(); }) == Why::Missing);
  CHECK(why([](auto&, auto& gone) { gone.first_term.reset(); }) == Why::Missing);
  CHECK(why([](auto&, auto& gone) { gone.first_node_number.reset(); }) ==
        Why::Missing);

  CHECK(why([](auto& in, auto&) { in.logs.erase("b"); }) == Why::NoReport);
  // Nor of a member that is not on the odd list.
  CHECK(why([](auto& in, auto& gone) {
          gone.members = {"a", "b", "c", "d"};
          gone.other = three();
          in.lost = {"e"};
        }) == Why::NoReport);
  // Nor does accepting a loss stand in for a report.
  CHECK(why([](auto& in, auto&) {
          in.logs.erase("b");
          in.accept_loss = "a";
        }) == Why::NoReport);

  CHECK(why([](auto&, auto& gone) { gone.first_term = 0; }) == Why::Invalid);
  CHECK(why([](auto&, auto& gone) { gone.first_node_number = 32'766; }) ==
        Why::Invalid);
  CHECK(why([](auto&, auto& gone) { gone.members = {"a", "b", "b"}; }) ==
        Why::Invalid);
  CHECK(why([](auto&, auto& gone) { gone.other = Nodes{"a"}; }) == Why::Invalid);
  CHECK(why([](auto&, auto& gone) { gone.other = three(); }) == Why::Invalid);
  CHECK(why([](auto&, auto& gone) { gone.other = Nodes{"a", "b", "c", "c"}; }) ==
        Why::Invalid);
  CHECK(why([](auto& in, auto&) { in.lost = {"a"}; }) == Why::Invalid);
  CHECK(why([](auto& in, auto&) { in.held_back = {"d"}; }) == Why::Invalid);
  CHECK(why([](auto& in, auto&) { in.cannot_lead = {"d"}; }) == Why::Invalid);
  CHECK(why([](auto& in, auto&) { in.accept_loss = "d"; }) == Why::Invalid);
  CHECK(why([](auto& in, auto&) {
          in.accept_loss = "a";
          in.cannot_lead = {"a"};
        }) == Why::Invalid);
  CHECK(why([](auto& in, auto&) { in.logs["a"] = {3, {kM2}}; }) == Why::Invalid);

  // With a record too.
  auto in = with_record(logs);
  in.held_back.reset();
  CHECK(refused(in) == Why::Missing);
  auto last = record();
  last.term = std::numeric_limits<std::uint64_t>::max();
  in.held_back.emplace();
  in.record = last;
  CHECK(refused(in) == Why::Invalid);
}

TEST_CASE("Recovery takes an equal log of a node that would be held back",
          "[cluster][recovery]") {
  auto r = record();
  r.members = {"a", "b"};
  auto in = with_record({{"a", {9, {kM1}}}, {"b", {9, {kM1}}}});
  in.record = r;
  in.held_back = {"b"};
  CHECK(leader(in) == "b");
  CHECK(start_from(in).hold_back.empty());

  const Log same{9, {kM1}};
  in = without_record({{"a", same}, {"b", same}, {"c", same}}, three(), {"a", "b"});
  CHECK(leader(in) == "c");
  in.held_back = {"b"};
  CHECK(start_from(in).hold_back.size() == 1);
}

TEST_CASE("Recovery compares the logs also if no majority has data without the best",
          "[cluster][recovery]") {
  auto r = record();
  r.members = {"a", "b"};
  r.markers = {{2, kM2}};
  auto in = with_record({{"a", {9, {kM1, kM2}}}, {"b", {8, {kM1}}}});
  in.record = r;
  in.cannot_lead = {"a"};
  CHECK(leader(in) == "b");
}

TEST_CASE("Recovery is refused if the nodes that may start cannot commit",
          "[cluster][recovery]") {
  // b and c are held back: one from before, and one because it is on one list.
  auto in = without_record(
      {{"a", {9, {kM1}}}, {"b", {7, {kM1}}}, {"c", {7, {kM1}}}}, three(), {"a", "b"});
  in.held_back = {"b"};
  CHECK(refused(in) == Why::CannotCommit);
  in.cannot_lead = {"a"};
  CHECK(!refused(in));
  CHECK(start_from(in).not_emptied == Nodes{"b", "c"});
  // A lost node starts empty, and can make the majority.
  in.cannot_lead.clear();
  in.logs.erase("c");
  in.lost = {"c"};
  CHECK(start_from(in).hold_back == Nodes{"b"});
  CHECK(start_from(in).not_emptied == Nodes{"b", "c"});
}

TEST_CASE("Recovery empties several nodes that were held back",
          "[cluster][recovery]") {
  auto r = record();
  r.members = {"a", "b", "c", "d", "e"};
  const Log led{9, {kM1, kM2}};
  auto in = with_record(
      {{"a", led}, {"b", led}, {"c", led}, {"d", {5, {kM1}}}, {"e", {5, {kM1}}}});
  in.record = r;
  in.held_back = {"d", "e"};
  const auto d = decide_recovery(in);
  REQUIRE(std::holds_alternative<StartNodes>(d));
  CHECK(std::get<StartNodes>(d).empty_first == Nodes{"d", "e"});
}

// ---------------------------------------------------------------------------
// Random clusters
// ---------------------------------------------------------------------------

namespace {

// Nodes with logs of entries, and a record that only the functions of
// term_record.h change. Steps are whole: what can go wrong between them is for the
// models in model-check/.
class Cluster {
public:
  explicit Cluster(std::uint64_t seed) : rng_{seed} {
    Nodes members;
    const auto n = 1 + pick(5);
    for (std::size_t i = 0; i < n; ++i) members.push_back(id(i));
    record_ = first_record("a", members, {});
    lists_ = {members, {}};
    logs_["a"];
    promote();
  }

  void run(std::size_t steps) {
    for (std::size_t i = 0; i < steps; ++i) {
      switch (pick(10)) {
        case 0: elect(); break;
        case 1: change_members(); break;
        case 2: case 3: case 4: case 5: write(); break;
        default: pull(); break;
      }
    }
  }

  // Loses disks, and perhaps the record, and recovers until the nodes can be
  // started. False if the rules do not decide; the cluster is not used after that.
  auto recover() -> bool {
    const auto lose = pick(4) == 0 ? pick(record_.members.size() + 1) : pick(2);
    for (std::size_t i = 0; i < lose; ++i) logs_.erase(any(known()));
    if (pick(2) == 0) gone_ = true;
    std::set<std::string> held;
    std::set<std::string> cannot_lead;
    for (;;) {
      RecoveryInput in;
      in.held_back = held;
      for (const auto& node : known()) {
        if (const auto it = logs_.find(node); it != logs_.end()) {
          in.logs[node] = report(it->second);
        } else {
          in.lost.insert(node);
        }
      }
      for (const auto& node : cannot_lead) {
        if (logs_.contains(node)) in.cannot_lead.insert(node);
      }
      if (gone_) {
        // The last change may be in the record though nobody saw that it is done.
        auto lists = lists_;
        if (!lists.second.empty() && pick(2) == 0) std::swap(lists.first, lists.second);
        in.record = GoneRecord{.members = lists.first,
                               .other = lists.second,
                               .first_term = highest_term_ + 1 + pick(3),
                               .first_node_number = record_.next_node_number};
      } else {
        in.record = record_;
      }

      const auto decision = decide_recovery(in);
      if (const auto* no = std::get_if<RecoveryRefused>(&decision)) {
        INFO(no->text);
        CHECK((no->why == Why::Undecided || no->why == Why::CannotCommit));
        // If everything is there, the rules decide, but for a longest log outside
        // the members.
        if (in.lost.empty() && in.cannot_lead.empty() &&
            (gone_ || record_.previous.size() <= record_.members.size())) {
          CHECK(no->why == Why::CannotCommit);
        }
        return false;
      }
      if (const auto* start = std::get_if<StartNodes>(&decision)) {
        for (const auto& node : start->empty_first) logs_.erase(node);
        return true;
      }

      const auto& from = std::get<StartFrom>(decision);
      CHECK(!from.accepted_loss);
      const auto& taken = logs_.at(from.next.leader);
      CAPTURE(from.next.leader, gone_, acked_.size());
      REQUIRE(taken.size() >= acked_.size());
      REQUIRE(std::equal(acked_.begin(), acked_.end(), taken.begin()));

      record_ = from.next;
      highest_term_ = record_.term;
      if (gone_) lists_ = {record_.members, {}};
      gone_ = false;
      held = {from.not_emptied.begin(), from.not_emptied.end()};
      const auto hold = from.hold_back;

      // The leader may fail at any point before its marker is committed.
      promote();
      for (std::size_t i = 0; i < 6 && !marker_committed(); ++i) pull(hold);
      if (pick(3) != 0 && marker_committed()) {
        for (const auto& node : hold) logs_.erase(node);
        return true;
      }
      if (pick(3) == 0) cannot_lead.insert(record_.leader);
      if (pick(6) == 0) logs_.erase(any(record_.members));
      if (++attempts_ > 8) return false;
    }
  }

  // All that a recovery may not lose.
  [[nodiscard]] auto acked() const -> std::size_t { return acked_.size(); }

private:
  struct Entry {
    std::uint64_t id{0};
    bool marker{false};
    friend auto operator==(const Entry&, const Entry&) -> bool = default;
  };
  using Entries = std::vector<Entry>;

  static auto id(std::size_t i) -> std::string {
    return std::string(1, static_cast<char>('a' + i));
  }
  auto pick(std::size_t n) -> std::size_t {
    return std::uniform_int_distribution<std::size_t>{0, n - 1}(rng_);
  }
  auto any(const Nodes& nodes) -> std::string { return nodes[pick(nodes.size())]; }

  static auto report(const Entries& log) -> Log {
    Log out{.durable_sequence = log.size(), .markers = {}};
    for (std::size_t i = 0; i < log.size(); ++i) {
      if (log[i].marker) out.markers.push_back({i + 1, log[i].id});
    }
    return out;
  }

  // The members, and the node of the list before.
  [[nodiscard]] auto known() const -> Nodes {
    auto out = lists_.first;
    for (const auto& node : lists_.second) {
      if (std::ranges::find(out, node) == out.end()) out.push_back(node);
    }
    return out;
  }

  void promote() {
    auto& log = logs_.at(record_.leader);
    const auto marker = ++entries_;
    log.push_back({marker, true});
    reached_.clear();
    if (pick(4) == 0) return;  // it crashes before it registers
    record_ = std::get<TermRecord>(
        register_marker(record_, record_.term, record_.leader, {log.size(), marker}));
    reached_[record_.leader] = log.size();
  }

  [[nodiscard]] auto leads() const -> bool {
    return record_.markers.contains(record_.term) && logs_.contains(record_.leader);
  }

  // How far a majority of `members` has reached in this term.
  [[nodiscard]] auto majority_at(const Nodes& members) const -> std::size_t {
    std::vector<std::size_t> at;
    for (const auto& node : members) {
      at.push_back(reached_.contains(node) ? reached_.at(node) : 0);
    }
    std::ranges::sort(at, std::greater{});
    return at[members.size() / 2];
  }

  [[nodiscard]] auto marker_committed() const -> bool {
    return leads() && majority_at(record_.members) >=
                          record_.markers.at(record_.term).since_sequence;
  }

  void acknowledge() {
    if (!marker_committed()) return;
    const auto at = majority_at(record_.members);
    const auto& log = logs_.at(record_.leader);
    REQUIRE(log.size() >= acked_.size());
    REQUIRE(std::equal(acked_.begin(), acked_.end(), log.begin()));
    if (at > acked_.size()) acked_.assign(log.begin(), log.begin() + offset(at));
    if (const auto next = prune(record_, record_.term, record_.leader);
        std::holds_alternative<TermRecord>(next)) {
      record_ = std::get<TermRecord>(next);
    }
  }

  void write() {
    if (!logs_.contains(record_.leader) || !leads()) return;
    logs_.at(record_.leader).push_back({++entries_, false});
    reached_[record_.leader] = logs_.at(record_.leader).size();
    acknowledge();
  }

  // A member takes the leader's log up to some point, and drops what it has beside
  // it.
  void pull(const Nodes& held = {}) {
    if (!leads()) return;
    const auto node = any(record_.members);
    if (node == record_.leader || std::ranges::find(held, node) != held.end()) return;
    follow(node);
    acknowledge();
  }

  void follow(const std::string& node) {
    // One without data has none until it has a whole copy.
    if (!logs_.contains(node)) return follow_to_end(node);
    const auto& from = logs_.at(record_.leader);
    auto& log = logs_[node];
    const auto same = std::ranges::mismatch(log, from).in2 - from.begin();
    const auto more = static_cast<std::size_t>(from.end() - (from.begin() + same));
    const auto at = static_cast<std::size_t>(same) + pick(more + 1);
    log.assign(from.begin(), from.begin() + offset(at));
    // Below the marker it does not count: reached_ says how far it follows.
    reached_[node] = at;
  }

  void elect() {
    record_ = raise(record_);
    highest_term_ = record_.term;
    auto promised = record_.members;
    std::ranges::shuffle(promised, rng_);
    promised.resize(promised.size() / 2 + 1 + pick(promised.size() - promised.size() / 2));
    std::erase_if(promised, [&](const auto& n) { return !logs_.contains(n); });
    if (promised.size() < record_.members.size() / 2 + 1) return;
    const auto best = std::ranges::max_element(promised, {}, [&](const auto& node) {
      const auto log = report(logs_.at(node));
      return rank(record_, log.durable_sequence, log.markers);
    });
    record_ = std::get<TermRecord>(name(record_, record_.term, *best));
    promote();
  }

  void change_members() {
    if (!marker_committed() || majority_at(record_.members) < acked_.size()) return;
    const auto node = id(pick(6));
    if (node == record_.leader) return;
    const bool remove = is_member(record_, node);
    if (!remove) follow_to_end(node);
    const auto next =
        remove ? remove_member(record_, record_.term, record_.leader, node)
               : add_member(record_, record_.term, record_.leader, node);
    const auto& changed = std::get<TermRecord>(next);
    if (majority_at(changed.members) < acked_.size()) return;
    record_ = changed;
    lists_ = {record_.members, record_.previous};
    acknowledge();
  }

  void follow_to_end(const std::string& node) {
    logs_[node] = logs_.at(record_.leader);
    reached_[node] = logs_.at(node).size();
  }

  static auto offset(std::size_t n) -> std::ptrdiff_t {
    return static_cast<std::ptrdiff_t>(n);
  }

  std::mt19937_64 rng_;
  TermRecord record_;
  std::pair<Nodes, Nodes> lists_;  // as the operator noted them
  std::map<std::string, Entries> logs_;
  std::map<std::string, std::size_t> reached_;  // in this term
  Entries acked_;
  std::uint64_t entries_{0};
  std::uint64_t highest_term_{1};
  bool gone_{false};
  int attempts_{0};
};

}  // namespace

TEST_CASE("Recovery loses no acknowledged commit when the rules decide",
          "[cluster][recovery]") {
  auto recovered_some = 0;
  auto undecided = 0;
  for (std::uint64_t seed = 0; seed < 20'000; ++seed) {
    CAPTURE(seed);
    Cluster cluster{seed};
    for (auto round = 0; round < 3; ++round) {
      cluster.run(40);
      if (!cluster.recover()) {
        ++undecided;
        break;
      }
      if (cluster.acked() > 2) ++recovered_some;
    }
  }
  CHECK(recovered_some > 1'000);
  CHECK(undecided > 1'000);
}

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The bytes of the messages between nodes (docs/implementation_design.md):
// what is written is read back, each version-1 message keeps its bytes, and
// bytes that no node writes are refused.

#include "wire.h"

#include <catch2/catch_test_macros.hpp>
#include <crc32c/crc32c.h>

#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace bytecask;
using namespace bytecask::cluster;
using namespace bytecask::cluster::wire;

namespace {

auto view(std::string_view s) -> BytesView {
  return std::as_bytes(std::span{s.data(), s.size()});
}
auto bytes(std::string_view s) -> Bytes {
  const auto v = view(s);
  return {v.begin(), v.end()};
}

auto hex(BytesView b) -> std::string {
  constexpr std::string_view digits = "0123456789abcdef";
  std::string out;
  for (const auto x : b) {
    out += digits[std::to_integer<std::size_t>(x >> 4U)];
    out += digits[std::to_integer<std::size_t>(x & std::byte{15})];
  }
  return out;
}

// The bytes before the checksum.
auto covered(const Bytes& message) -> BytesView {
  return BytesView{message}.first(message.size() - 4);
}

// `body` with the checksum that belongs to it.
auto sealed(BytesView body) -> Bytes {
  Bytes out{body.begin(), body.end()};
  const auto crc =
      crc32c::Crc32c(reinterpret_cast<const char*>(out.data()), out.size());
  for (unsigned i = 0; i < 4; ++i)
    out.push_back(static_cast<std::byte>((crc >> (8U * i)) & 0xFFU));
  return out;
}

template <typename F>
auto rejected_as(F&& f) -> std::optional<RejectReason> {
  try {
    f();
  } catch (const WireError& e) {
    return e.rejection().reason;
  }
  return std::nullopt;
}

constexpr ChangeMarker kMarker{7, 0x0102030405060708};
constexpr Position kAt{9, kMarker};

auto sample_plan() -> WritePlan {
  WritePlan plan{5, kMarker};
  plan.put(view("a"), view("1"));
  plan.del(view("b"));
  plan.del_range(view("c"), view("d"));
  plan.put(view(""), view(""));
  plan.ensure_unchanged(view("z"));
  plan.ensure_present(view("b"));
  plan.ensure_absent(view(""));
  plan.ensure_range_unchanged(view("m"), view("n"));
  return plan;
}

auto sample_slice() -> Slice {
  Slice slice{ChangeHeader{kMarker, 9}};
  slice.add({10, EntryType::Put, view("k"), view("v")});
  slice.add({11, EntryType::RangeDel, view("a"), view("b")});
  return slice;
}

// One of each, with the term 3.
auto sample_requests() -> std::vector<Request> {
  return {PromiseRequest{},
          ConfirmRequest{0xAB},
          PullRequest{kAt, 1, 2, 3, 4, 5, 6, 7},
          RewindInfoRequest{9, {{1, 2}, kMarker}},
          OpenRequest{0xCD, std::nullopt},
          OpenRequest{0xCD, 0xEF},
          CommitRequest{1, 2, Ack::Majority, encode_plan(sample_plan())},
          SettleRequest{1, 2},
          CatchUpRequest{1},
          DrainRequest{"n2"}};
}

// Calls f with one reply of each shape, and with a refusal.
template <typename F>
void for_each_reply(F&& f) {
  f(ReplyMessage<PromiseRequest>{3, PromiseReply{true, 9, {{1, 2}, kMarker}}});
  f(ReplyMessage<ConfirmRequest>{3, ConfirmReply{0xAB}});
  f(ReplyMessage<PullRequest>{
      3, PullReply{PullAccepted{1, 2, 3, 4, sample_slice()}}});
  f(ReplyMessage<PullRequest>{3, PullReply{PullDenied::CopyNeeded}});
  f(ReplyMessage<RewindInfoRequest>{3, RewindInfoReply{kAt, true}});
  f(ReplyMessage<OpenRequest>{3, OpenReply{Opened{}}});
  f(ReplyMessage<OpenRequest>{3, OpenReply{OtherSession{0xEF}}});
  f(ReplyMessage<CommitRequest>{3, PlanOutcome{Outcome::Committed, kAt}});
  f(ReplyMessage<SettleRequest>{3,
                                PlanOutcome{Outcome::NotApplied, std::nullopt}});
  f(ReplyMessage<CatchUpRequest>{3, CatchUpReply{kAt}});
  f(ReplyMessage<DrainRequest>{3, DrainReply{2500}});
  f(ReplyMessage<CommitRequest>{4, Refusal::HigherTerm});
}

// Reads `message` as whichever message it is and writes it again. nullopt if
// it is refused.
auto request_again(BytesView message) -> std::optional<Bytes> {
  try {
    return encode(decode_request(message));
  } catch (const WireError&) {
    return std::nullopt;
  }
}
template <typename R>
auto reply_again(BytesView message) -> std::optional<Bytes> {
  try {
    return std::visit([](const auto& m) { return encode(m); },
                      decode_reply<R>(message));
  } catch (const WireError&) {
    return std::nullopt;
  }
}

// Every way to cut `message` short, and random changes under a checksum that
// fits them: each is refused, or is itself what a node would write.
template <typename Again>
void check_no_other_bytes(const Bytes& message, const Again& again,
                          std::mt19937& rng) {
  const auto body = covered(message);
  for (std::size_t n = 0; n < message.size(); ++n)
    CHECK_FALSE(again(BytesView{message}.first(n)));
  for (std::size_t n = 0; n < body.size(); ++n) {
    const auto cut = sealed(body.first(n));
    const auto out = again(cut);
    CHECK((!out || *out == cut));
  }
  for (std::size_t i = 0; i < message.size(); ++i) {
    auto flipped = message;
    flipped[i] ^= std::byte{1} << (rng() % 8);
    CHECK_FALSE(again(flipped));
  }
  for (int round = 0; round < 500; ++round) {
    Bytes changed{body.begin(), body.end()};
    changed[rng() % changed.size()] = static_cast<std::byte>(rng() & 0xFFU);
    if (rng() % 4 == 0) changed.push_back(static_cast<std::byte>(rng() % 3));
    const auto candidate = sealed(changed);
    const auto out = again(candidate);
    if (out) CHECK(*out == candidate);
  }
}

auto same(const WritePlan& a, const WritePlan& b) -> bool {
  const auto eq = [](BytesView x, BytesView y) {
    return std::ranges::equal(x, y);
  };
  return a.read_sequence() == b.read_sequence() &&
         a.read_marker() == b.read_marker() &&
         std::ranges::equal(a.writes(), b.writes(),
                            [&](const auto& x, const auto& y) {
                              return x.kind == y.kind && eq(x.key, y.key) &&
                                     eq(x.value, y.value);
                            }) &&
         std::ranges::equal(a.guards(), b.guards(),
                            [&](const auto& x, const auto& y) {
                              return x.kind == y.kind && eq(x.key, y.key);
                            }) &&
         std::ranges::equal(a.range_guards(), b.range_guards(),
                            [&](const auto& x, const auto& y) {
                              return eq(x.from, y.from) && eq(x.to, y.to);
                            });
}

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(std::string_view name)
      : path{std::filesystem::temp_directory_path() /
             ("bytecask_cluster_wire_" + std::to_string(::getpid()) + "_" +
              std::string{name})} {
    std::filesystem::remove_all(path);
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
};

auto contents(const DB& db) -> std::vector<std::pair<Bytes, Bytes>> {
  std::vector<std::pair<Bytes, Bytes>> out;
  for (const auto& e : db.iter_from({}))
    out.emplace_back(Bytes{e.key.begin(), e.key.end()},
                     Bytes{e.value.begin(), e.value.end()});
  return out;
}

}  // namespace

TEST_CASE("Cluster wire: every request is read back as it was written") {
  for (const auto& body : sample_requests()) {
    const auto message = encode(RequestMessage{3, body});
    const auto back = decode_request(message);
    CHECK(back.term == 3);
    CHECK(back.body.index() == body.index());
    CHECK(encode(back) == message);
  }
  // Writing again what was read would hide a field left out of both.
  const auto pull = std::get<PullRequest>(
      decode_request(encode(RequestMessage{3, PullRequest{kAt, 1, 2, 3, 4, 5, 6, 7}}))
          .body);
  CHECK(pull.at == kAt);
  CHECK(pull.max_bytes == 1);
  CHECK(pull.last_committed == 2);
  CHECK(pull.last_vacuum_bound == 3);
  CHECK(pull.echo_token == 4);
  CHECK(pull.max_key_bytes == 5);
  CHECK(pull.max_value_bytes == 6);
  CHECK(pull.max_plan_bytes == 7);
}

TEST_CASE("Cluster wire: version 1 keeps its bytes") {
  // A change here is a new version of the protocol.
  const std::vector<std::string> requests{
      "01010300000000000000",
      "01020300000000000000ab00000000000000",
      "0103030000000000000009000000000000000700000000000000080706050403020101"
      "00000000000000020000000000000003000000000000000400000000000000050000000"
      "60000000700000000000000",
      "010403000000000000000900000000000000020000000100000000000000020000000000"
      "000007000000000000000807060504030201",
      "01050300000000000000cd0000000000000000",
      "01050300000000000000cd0000000000000001ef00000000000000",
      "010603000000000000000100000000000000020000000000000001650000000105000000"
      "000000000700000000000000080706050403020104000000000100000061010000003101"
      "010000006202010000006301000000640000000000000000000300000001000000000001"
      "0000006202010000007a01000000010000006d010000006e",
      "0107030000000000000001000000000000000200000000000000",
      "010803000000000000000100000000000000",
      "01090300000000000000020000006e32",
  };
  const auto samples = sample_requests();
  REQUIRE(samples.size() == requests.size());
  for (std::size_t i = 0; i < samples.size(); ++i)
    CHECK(hex(covered(encode(RequestMessage{3, samples[i]}))) == requests[i]);

  std::vector<std::string> replies;
  for_each_reply([&](const auto& reply) {
    replies.push_back(hex(covered(encode(reply))));
  });
  CHECK(replies ==
        std::vector<std::string>{
            "0101030000000000000000010900000000000000020000000100000000000000020000"
            "000000000007000000000000000807060504030201",
            "0102030000000000000000ab00000000000000",
            "0103030000000000000000000100000000000000020000000000000003000000000000"
            "0004000000000000000900000000000000070000000000000008070605040302012600"
            "00000a0000000000000001010000006b01000000760b00000000000000050100000061"
            "0100000062",
            "01030300000000000000000101",
            "0104030000000000000000090000000000000007000000000000000807060504030201"
            "01",
            "010503000000000000000000",
            "010503000000000000000001ef00000000000000",
            "0106030000000000000000000109000000000000000700000000000000080706050403"
            "0201",
            "01070300000000000000000300",
            "0108030000000000000000090000000000000007000000000000000807060504030201",
            "0109030000000000000000c409000000000000",
            "0106040000000000000001"});
  CHECK(hex(encode(Rejection{RejectReason::Version, 1, 2})) == "000101023931bf1f");
}

TEST_CASE("Cluster wire: every reply is read back as it was written") {
  for_each_reply([]<typename R>(const ReplyMessage<R>& reply) {
    const auto message = encode(reply);
    const auto back = decode_reply<R>(message);
    REQUIRE(std::holds_alternative<ReplyMessage<R>>(back));
    const auto& read = std::get<ReplyMessage<R>>(back);
    CHECK(read.term == reply.term);
    CHECK(read.body.index() == reply.body.index());
    CHECK(encode(read) == message);
  });
}

TEST_CASE("Cluster wire: only what a node writes is read") {
  std::mt19937 rng{20270102};
  for (const auto& body : sample_requests())
    check_no_other_bytes(encode(RequestMessage{3, body}), request_again, rng);
  for_each_reply([&]<typename R>(const ReplyMessage<R>& reply) {
    check_no_other_bytes(encode(reply), reply_again<R>, rng);
  });
  check_no_other_bytes(encode(Rejection{RejectReason::Version, 1, 2}),
                       reply_again<PullRequest>, rng);
}

TEST_CASE("Cluster wire: a request of another version is answered with the versions spoken") {
  auto message = encode(RequestMessage{3, ConfirmRequest{1}});
  Bytes body{covered(message).begin(), covered(message).end()};
  for (const auto version : {std::uint8_t{0}, std::uint8_t{kNewestVersion + 1}}) {
    body[0] = std::byte{version};
    CHECK(rejected_as([&] { (void)decode_request(sealed(body)); }) ==
          RejectReason::Version);
  }
  // Bytes of a later version need not look like ours past the first.
  CHECK(rejected_as([&] { (void)decode_request(sealed(view("\x02"))); }) ==
        RejectReason::Version);
  CHECK(rejected_as([&] { (void)decode_request({}); }) ==
        RejectReason::Malformed);

  const Rejection rejection{RejectReason::Version, 1, 2};
  const auto back = decode_reply<CommitRequest>(encode(rejection));
  REQUIRE(std::holds_alternative<Rejection>(back));
  CHECK(std::get<Rejection>(back) == rejection);
}

TEST_CASE("Cluster wire: a reply is read only as the answer to its request") {
  const auto reply = encode(ReplyMessage<CommitRequest>{
      3, PlanOutcome{Outcome::Committed, kAt}});
  CHECK_NOTHROW(decode_reply<CommitRequest>(reply));
  CHECK_THROWS_AS(decode_reply<SettleRequest>(reply), WireError);
  CHECK_THROWS_AS(decode_reply<CommitRequest>({}), WireError);
}

TEST_CASE("Cluster wire: an outcome has a position exactly where it means one") {
  const auto message = [](Outcome outcome, bool at) {
    return ReplyMessage<CommitRequest>{
        3, PlanOutcome{outcome, at ? std::optional{kAt} : std::nullopt}};
  };
  for (const auto outcome :
       {Outcome::Committed, Outcome::Conflict, Outcome::TooOld}) {
    CHECK_NOTHROW(encode(message(outcome, true)));
    CHECK_THROWS_AS(encode(message(outcome, false)), std::invalid_argument);
  }
  CHECK_NOTHROW(encode(message(Outcome::NotApplied, false)));
  CHECK_THROWS_AS(encode(message(Outcome::NotApplied, true)),
                  std::invalid_argument);
  CHECK_NOTHROW(encode(message(Outcome::Unknown, true)));
  CHECK_NOTHROW(encode(message(Outcome::Unknown, false)));
}

TEST_CASE("Cluster wire: a plan is read back as it was built") {
  const auto plan = sample_plan();
  CHECK(same(decode_plan(encode_plan(plan), {}), plan));
  CHECK(same(decode_plan(encode_plan(WritePlan{}), {}), WritePlan{}));

  std::mt19937 rng{20270102};
  const auto random_bytes = [&](std::size_t most) {
    Bytes b(rng() % (most + 1));
    for (auto& x : b) x = static_cast<std::byte>(rng() & 0xFFU);
    return b;
  };
  for (int round = 0; round < 200; ++round) {
    const bool based = rng() % 2 == 0;
    auto p = based ? WritePlan{rng(), ChangeMarker{rng(), rng()}} : WritePlan{};
    const auto range = [&](auto&& f) {
      auto from = random_bytes(12);
      auto to = random_bytes(12);
      if (to < from) std::swap(from, to);
      if (from == to) to.push_back(std::byte{0});
      f(from, to);
    };
    for (auto n = rng() % 8; n > 0; --n) {
      switch (rng() % 3) {
        case 0: p.put(random_bytes(12), random_bytes(40)); break;
        case 1: p.del(random_bytes(12)); break;
        default: range([&](auto& f, auto& t) { p.del_range(f, t); }); break;
      }
    }
    for (auto n = rng() % 6; n > 0; --n) {
      const auto key = random_bytes(12);
      const auto kind = rng() % (based ? 3 : 2);
      try {
        if (kind == 0) p.ensure_present(key);
        if (kind == 1) p.ensure_absent(key);
        if (kind == 2) p.ensure_unchanged(key);
      } catch (const std::logic_error&) {
        // Another guard holds this key already.
      }
    }
    if (based)
      for (auto n = rng() % 3; n > 0; --n)
        range([&](auto& f, auto& t) { p.ensure_range_unchanged(f, t); });
    const auto encoded = encode_plan(p);
    const auto back = decode_plan(encoded, {});
    CHECK(same(back, p));
    CHECK(encode_plan(back) == encoded);
  }
}

TEST_CASE("Cluster wire: a plan is rebuilt under the limits of the receiver") {
  WritePlan plan{SizeLimits{100, 100}};
  plan.put(bytes(std::string(50, 'k')), bytes(std::string(60, 'v')));
  const auto encoded = encode_plan(plan);
  CHECK_NOTHROW(decode_plan(encoded, SizeLimits{50, 60}));
  CHECK_THROWS_AS(decode_plan(encoded, SizeLimits{49, 60}),
                  std::invalid_argument);
  CHECK_THROWS_AS(decode_plan(encoded, SizeLimits{50, 59}),
                  std::invalid_argument);
}

TEST_CASE("Cluster wire: bytes that are no plan are refused") {
  const auto none = std::string(12, '\0');  // no writes, guards, range guards
  const auto decode = [](const std::string& s) {
    (void)decode_plan(view(s), {});
  };
  using namespace std::string_literals;
  const auto one = "\1\0\0\0"s;
  const auto two = "\2\0\0\0"s;
  const auto zero = "\0\0\0\0"s;
  CHECK_NOTHROW(decode("\0"s + none));
  CHECK_THROWS_AS(decode(""), WireError);
  CHECK_THROWS_AS(decode("\2"s + none), WireError);
  CHECK_THROWS_AS(decode("\0"s + none + "\0"s), WireError);
  // Counts and lengths far past the end.
  CHECK_THROWS_AS(decode("\0\xff\xff\xff\xff"s), WireError);
  CHECK_THROWS_AS(decode("\0"s + one + "\1\xff\xff\xff\xff"s), WireError);
  // Guards in order, in reverse, and twice.
  const auto absent = [&](char key) { return "\1"s + one + key; };
  CHECK_NOTHROW(
      decode("\0"s + zero + two + absent('a') + absent('b') + zero));
  CHECK_THROWS_AS(
      decode("\0"s + zero + two + absent('b') + absent('a') + zero), WireError);
  CHECK_THROWS_AS(
      decode("\0"s + zero + two + absent('a') + absent('a') + zero), WireError);
  // Guards that need a base, without one.
  CHECK_THROWS_AS(decode("\0"s + zero + one + "\2"s + one + "a"s + zero),
                  WireError);
  CHECK_THROWS_AS(
      decode("\0"s + zero + zero + one + one + "a"s + one + "b"s), WireError);
}

TEST_CASE("Cluster wire: a slice carries a leader's history to a follower") {
  const TempDir leader_dir{"leader"};
  const TempDir follower_dir{"follower"};
  auto leader = DB::open(leader_dir.path);
  Options follower_options;
  follower_options.initial_mode = Mode::Follower;
  auto follower = DB::open(follower_dir.path, follower_options);

  for (int i = 0; i < 20; ++i) {
    const auto key = "k" + std::to_string(i);
    leader.put({}, view(key), view("v" + std::to_string(i)));
  }
  leader.del_range({}, view("k1"), view("k15"));
  (void)leader.del({}, view("k3"));
  auto plan = decode_plan(encode_plan(sample_plan()), {});
  CHECK(leader.apply_batch({}, std::move(plan)).error() == PlanRefusal::TooOld);
  WritePlan batch;
  batch.put(view("x"), view(""));
  batch.put(view(""), view("y"));
  CHECK(leader.apply_batch({}, decode_plan(encode_plan(batch), {}))
            .has_value());

  const auto snap = leader.snapshot();
  while (follower.durable_sequence() < snap.sequence()) {
    auto changes =
        leader.changes_since(snap, follower.durable_sequence(), 100);
    Slice slice{changes.header};
    for (const auto& entry : changes.entries) slice.add(entry);
    const auto message = encode(ReplyMessage<PullRequest>{
        1, PullReply{PullAccepted{0, 0, 0, 1, std::move(slice)}}});
    const auto reply = decode_reply<PullRequest>(message);
    const auto& accepted = std::get<PullAccepted>(
        std::get<PullReply>(std::get<ReplyMessage<PullRequest>>(reply).body));
    follower.ingest(accepted.slice.header, accepted.slice.entries());
  }
  CHECK(contents(follower) == contents(leader));
  CHECK(follower.markers() == leader.markers());
}

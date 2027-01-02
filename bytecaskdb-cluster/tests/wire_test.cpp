// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The messages between nodes (proto/cluster.proto): what is written is read
// back, the bytes of a released message stay readable, a later release may add
// fields, and what this one cannot read is refused.

#include <bytecask_cluster.hpp>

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

// Imports a module, so after the standard headers.
#include "wire_samples.h"

import bytecask.cluster.wire;

using namespace bytecask;
using namespace bytecask::cluster;
using namespace bytecask::cluster::wire;
using namespace bytecask::cluster::wire::samples;

namespace {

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

auto unhex(std::string_view s) -> Bytes {
  Bytes out;
  for (std::size_t i = 0; i < s.size(); i += 2)
    out.push_back(static_cast<std::byte>(
        std::stoi(std::string{s.substr(i, 2)}, nullptr, 16)));
  return out;
}

// The bytes before the checksum field.
auto covered(const Bytes& message) -> BytesView {
  return BytesView{message}.first(message.size() - 5);
}

// `body` with the checksum that belongs to it.
auto sealed(BytesView body) -> Bytes {
  Bytes out{body.begin(), body.end()};
  const auto crc =
      crc32c::Crc32c(reinterpret_cast<const char*>(out.data()), out.size());
  out.push_back(std::byte{0x7d});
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

// A field of bytes, as Protocol Buffers writes one: its number, its length, and
// less than 128 bytes.
auto field(unsigned number, BytesView content) -> Bytes {
  Bytes out{static_cast<std::byte>((number << 3U) | 2U),
            static_cast<std::byte>(content.size())};
  out.insert(out.end(), content.begin(), content.end());
  return out;
}
auto operator+(Bytes a, BytesView b) -> Bytes {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

// Each way to cut `message` short or to change one of its bytes is refused.
// Under a checksum that fits, a change is refused, or read as a message that
// can be written and read again.
template <typename Read>
void check_damage(const Bytes& message, const Read& read, std::mt19937& rng) {
  const auto refused = [&](BytesView b) {
    return rejected_as([&] { (void)read(b); }).has_value();
  };
  for (std::size_t n = 0; n < message.size(); ++n)
    CHECK(refused(BytesView{message}.first(n)));
  for (std::size_t i = 0; i < message.size(); ++i) {
    auto flipped = message;
    flipped[i] ^= std::byte{1} << (rng() % 8);
    CHECK(refused(flipped));
  }
  const auto check_sealed = [&](BytesView body) {
    try {
      const auto got = read(sealed(body));
      CHECK(read(encode(got)) == got);
    } catch (const WireError&) {
    }
  };
  const auto body = covered(message);
  for (std::size_t n = 0; n < body.size(); ++n) check_sealed(body.first(n));
  for (int round = 0; round < 500 && !body.empty(); ++round) {
    Bytes changed{body.begin(), body.end()};
    changed[rng() % changed.size()] = static_cast<std::byte>(rng() & 0xFFU);
    check_sealed(changed);
  }
}
template <typename R>
auto read_reply(BytesView b) -> ReplyMessage<R> {
  return std::get<ReplyMessage<R>>(decode_reply<R>(b));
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

TEST_CASE("Cluster wire: every message is read back as it was written") {
  for (const auto& body : sample_requests()) {
    const RequestMessage message{3, body};
    CHECK(decode_request(encode(message)) == message);
  }
  for_each_reply([]<typename R>(const ReplyMessage<R>& reply) {
    CHECK(read_reply<R>(encode(reply)) == reply);
  });
  for (const auto reason : {RejectReason::Unsupported, RejectReason::Malformed})
    CHECK(std::get<Rejection>(decode_reply<PullRequest>(
              encode(Rejection{reason}))) == Rejection{reason});
}

TEST_CASE("Cluster wire: every refusal is read back as it was written") {
  for (const auto refusal :
       {Refusal::HigherTerm, Refusal::NotLeading, Refusal::NotMember,
        Refusal::NoData, Refusal::NotReady, Refusal::NoSession,
        Refusal::BadTarget}) {
    const ReplyMessage<PullRequest> reply{3, refusal};
    CHECK(read_reply<PullRequest>(encode(reply)) == reply);
  }
  for (const auto denied : {PullDenied::Forked, PullDenied::CopyNeeded,
                            PullDenied::LimitsTooLow}) {
    const ReplyMessage<PullRequest> reply{3, PullReply{denied}};
    CHECK(read_reply<PullRequest>(encode(reply)) == reply);
  }
}

TEST_CASE("Cluster wire: released bytes stay readable") {
  // Written by the first release that has the message. A failure here means that
  // a field of the schema was renumbered or changed its type: nodes of two
  // releases would misread each other. Add a line for a new message; never
  // change one.
  const std::vector<std::string> requests{
      "080312007d3d298d4c",
      "08031a0909ab000000000000007d81e9aad7",
      "080322260a0f0809120b08071108070605040302011001180220032904000000000000"
      "003005380640077d6940fe30",
      "08032a1c0809120b0801110200000000000000120b08071108070605040302017d84c4"
      "6da5",
      "0803320909cd000000000000007d1720d064",
      "0803321209cd0000000000000011ef000000000000007d7e2e9a93",
      "08033a570901000000000000001002180222480a0f0805120b08071108070605040302"
      "0112080a060a0161120131120312016212081a060a016312016412020a001a0208021a"
      "0508011201621a05080312017a22060a016d12016e7d5b5483fc",
      "08033a0d090100000000000000100218017db85545b3",
      "0803420b09010000000000000010027df89eab03",
      "08034a090901000000000000007dd4dad610",
      "080352040a026e327d0e2a0420",
  };
  const auto samples = sample_requests();
  REQUIRE(samples.size() == requests.size());
  for (std::size_t i = 0; i < samples.size(); ++i) {
    CAPTURE(hex(encode(RequestMessage{3, samples[i]})));
    CHECK(decode_request(unhex(requests[i])) == RequestMessage{3, samples[i]});
  }

  const std::vector<std::string> replies{
      "0803121e080110091a0b08011102000000000000001a0b08071108070605040302017d"
      "b6e649d0",
      "08031a0909ab000000000000007d81e9aad7",
      "0803223c0a3a0801100218032104000000000000002a290a0f0809120b080711080706"
      "0504030201120a080a10011a016b220176120a080b10051a01612201627dc6b53011",
      "0803220210027d1030cc86",
      "08032a130a0f0809120b080711080706050403020110017d68272b73",
      "080332020a007d0df3070b",
      "0803320911ef000000000000007d88ded036",
      "08033a130801120f0809120b08071108070605040302017dcc2a7073",
      "0803420208047dadae3f7e",
      "080342130805120f0809120b08071108070605040302017dda38281e",
      "08034a110a0f0809120b08071108070605040302017d311814f3",
      "0803520308c4137d8756dd1a",
      "080458017d05fb508f",
      "080358067d87fb6a2f",
      "080358077d847801dd",
  };
  std::size_t n = 0;
  for_each_reply([&]<typename R>(const ReplyMessage<R>& reply) {
    CAPTURE(hex(encode(reply)));
    REQUIRE(n < replies.size());
    CHECK(read_reply<R>(unhex(replies[n++])) == reply);
  });
  CHECK(n == replies.size());
}

TEST_CASE("Cluster wire: each value of an enumeration has its number") {
  // Written out, not encoded: the same mistake in reading and in writing would
  // not show.
  const auto number = [](unsigned field_number, std::size_t n) {
    return Bytes{static_cast<std::byte>(field_number << 3U),
                 static_cast<std::byte>(n)};
  };
  const auto position = field(2, field(2, {}));
  const auto check = [](const auto& values, const auto& read) {
    std::size_t n = 0;
    for (const auto value : values) {
      CAPTURE(n + 1);
      CHECK(read(++n) == value);
    }
  };
  check(std::initializer_list<Refusal>{
            Refusal::HigherTerm, Refusal::NotLeading, Refusal::NotMember,
            Refusal::NoData, Refusal::NotReady, Refusal::NoSession,
            Refusal::BadTarget},
        [&](std::size_t n) {
          return std::get<Refusal>(
              read_reply<DrainRequest>(sealed(number(11, n))).body);
        });
  check(std::initializer_list<RejectReason>{RejectReason::Unsupported,
                                            RejectReason::Malformed},
        [&](std::size_t n) {
          return std::get<Rejection>(
                     decode_reply<DrainRequest>(sealed(number(12, n))))
              .reason;
        });
  check(std::initializer_list<PullDenied>{PullDenied::Forked,
                                          PullDenied::CopyNeeded,
                                          PullDenied::LimitsTooLow},
        [&](std::size_t n) {
          return std::get<PullDenied>(std::get<PullReply>(
              read_reply<PullRequest>(sealed(field(4, number(2, n)))).body));
        });
  check(std::initializer_list<Ack>{Ack::Caller, Ack::Majority},
        [&](std::size_t n) {
          return std::get<CommitRequest>(
                     decode_request(sealed(field(7, number(3, n)))).body)
              .ack;
        });
  check(std::initializer_list<Outcome>{Outcome::Committed, Outcome::Conflict,
                                       Outcome::TooOld, Outcome::NotApplied,
                                       Outcome::Unknown},
        [&](std::size_t n) {
          const auto outcome = number(1, n) + (n == 4 ? Bytes{} : position);
          return std::get<PlanOutcome>(
                     read_reply<CommitRequest>(sealed(field(7, outcome))).body)
              .outcome;
        });
  check(std::initializer_list<GuardKind>{GuardKind::Present, GuardKind::Absent,
                                         GuardKind::Unchanged},
        [&](std::size_t n) {
          return decode_plan(field(1, field(2, {})) + field(3, number(1, n)), {})
              .guards()
              .front()
              .kind;
        });
  check(std::initializer_list<EntryType>{
            EntryType::Put, EntryType::Delete, EntryType::BulkBegin,
            EntryType::BulkEnd, EntryType::RangeDel, EntryType::ChangeMarker},
        [&](std::size_t n) {
          const auto slice =
              field(1, field(2, {})) + field(2, number(2, n));
          const auto reply = read_reply<PullRequest>(
              sealed(field(4, field(1, field(5, slice)))));
          return std::get<PullAccepted>(std::get<PullReply>(reply.body))
              .slice.entries()
              .front()
              .entry_type;
        });
}

TEST_CASE("Cluster wire: a damaged message is refused") {
  std::mt19937 rng{20270102};
  for (const auto& body : sample_requests())
    check_damage(encode(RequestMessage{3, body}), decode_request, rng);
  for_each_reply([&]<typename R>(const ReplyMessage<R>& reply) {
    check_damage(
        encode(reply),
        [](BytesView b) {
          const auto got = decode_reply<R>(b);
          // A change can turn a reply into a Rejection, which has its own test.
          if (std::holds_alternative<Rejection>(got)) throw WireError{"rejected"};
          return std::get<ReplyMessage<R>>(got);
        },
        rng);
  });
}

TEST_CASE("Cluster wire: a field of a later release is passed over") {
  const RequestMessage request{3, ConfirmRequest{7}};
  const auto later = field(14, view("new"));
  const auto message = encode(request);
  CHECK(decode_request(sealed(
            Bytes{covered(message).begin(), covered(message).end()} + later)) ==
        request);
  const ReplyMessage<DrainRequest> reply{3, DrainReply{2500}};
  const auto answer = encode(reply);
  CHECK(read_reply<DrainRequest>(sealed(
            Bytes{covered(answer).begin(), covered(answer).end()} + later)) ==
        reply);
}

TEST_CASE("Cluster wire: a field of a later release in any request or reply is passed over") {
  const auto later = field(14, view("new"));
  // The message with `later` at the end of its body; none if the body is no
  // message but a number.
  const auto extended = [&](const Bytes& message) -> std::optional<Bytes> {
    Bytes out{covered(message).begin(), covered(message).end()};
    // The term takes two bytes, the tag of the body one and its length one.
    REQUIRE(out.size() >= 4);
    REQUIRE(out[0] == std::byte{8});
    if ((out[2] & std::byte{7}) != std::byte{2}) return std::nullopt;
    REQUIRE(std::to_integer<std::size_t>(out[3]) == out.size() - 4);
    REQUIRE(out.size() - 4 + later.size() < 128);
    out[3] = static_cast<std::byte>(out.size() - 4 + later.size());
    return sealed(out + later);
  };
  for (const auto& request : sample_requests()) {
    const RequestMessage message{3, request};
    const auto with_later = extended(encode(message));
    REQUIRE(with_later);
    CHECK(decode_request(*with_later) == message);
  }
  for_each_reply([&]<typename R>(const ReplyMessage<R>& reply) {
    const auto with_later = extended(encode(reply));
    CHECK(with_later.has_value() == !std::holds_alternative<Refusal>(reply.body));
    if (with_later) CHECK(read_reply<R>(*with_later) == reply);
  });

  // Inside a position and a marker, and in an accepted PULL.
  const auto at = field(2, later) + later;
  const auto pull = decode_request(sealed(field(4, field(1, at))));
  CHECK(std::get<PullRequest>(pull.body) ==
        PullRequest{.at = Position{0, ChangeMarker{0, 0}}});
  const auto accepted = field(5, field(1, field(2, {}))) + later;
  CHECK_NOTHROW(read_reply<PullRequest>(sealed(field(4, field(1, accepted)))));
}

TEST_CASE("Cluster wire: what a later release asks for is unsupported, not malformed") {
  const auto reason = [](BytesView body) {
    return rejected_as([&] { (void)decode_request(sealed(body)); });
  };
  // A kind of request that is not in the schema.
  CHECK(reason(field(14, {})) == RejectReason::Unsupported);
  CHECK(reason({}) == RejectReason::Unsupported);
  // COMMIT with an Ack that is not.
  CHECK(reason(field(7, view("\x18\x09"))) == RejectReason::Unsupported);
  CHECK(reason(field(7, view("\x18\x01"))) == std::nullopt);
  // Bytes that are in no schema.
  CHECK(reason(view("\x07")) == RejectReason::Malformed);
  CHECK(rejected_as([&] { (void)decode_request({}); }) ==
        RejectReason::Malformed);
  // A PULL that says no position, and one without its marker.
  CHECK(reason(field(4, {})) == RejectReason::Malformed);
  CHECK(reason(field(4, field(1, {}))) == RejectReason::Malformed);
  // Answers without their position, that name neither of their cases, or an
  // accepted PULL no slice.
  CHECK_THROWS_AS(decode_reply<CatchUpRequest>(sealed(field(9, {}))), WireError);
  CHECK_THROWS_AS(decode_reply<RewindInfoRequest>(sealed(field(5, {}))),
                  WireError);
  CHECK_THROWS_AS(decode_reply<OpenRequest>(sealed(field(6, {}))), WireError);
  CHECK_THROWS_AS(decode_reply<PullRequest>(sealed(field(4, {}))), WireError);
  CHECK_THROWS_AS(decode_reply<PullRequest>(sealed(field(4, field(1, {})))),
                  WireError);
}

TEST_CASE("Cluster wire: a plan or a slice with an unknown part is refused whole") {
  const auto plan_reason = [](const Bytes& encoded) {
    return rejected_as([&] { (void)decode_plan(encoded, {}); });
  };
  const auto later = field(9, view("new"));
  const auto put = field(1, field(1, view("k")));
  const auto guard = Bytes{std::byte{8}, std::byte{1}} + field(2, view("k"));
  CHECK(plan_reason(field(2, put) + field(3, guard)) == std::nullopt);
  // In the plan, in a write, in a put, in a range, in a guard, in the base.
  CHECK(plan_reason(field(2, put) + later) == RejectReason::Unsupported);
  CHECK(plan_reason(field(2, put + later)) == RejectReason::Unsupported);
  CHECK(plan_reason(field(2, field(1, field(1, view("k")) + later))) ==
        RejectReason::Unsupported);
  CHECK(plan_reason(field(2, field(3, field(2, view("k")) + later))) ==
        RejectReason::Unsupported);
  CHECK(plan_reason(field(3, guard + later)) == RejectReason::Unsupported);
  CHECK(plan_reason(field(1, field(2, {}) + later)) ==
        RejectReason::Unsupported);
  CHECK(plan_reason(field(1, field(2, later))) == RejectReason::Unsupported);
  CHECK(plan_reason(field(1, field(2, {})) + field(4, field(2, view("k")) + later)) ==
        RejectReason::Unsupported);
  // A write or a guard of a kind that is not in the schema.
  CHECK(plan_reason(field(2, later)) == RejectReason::Unsupported);
  CHECK(plan_reason(field(2, {})) == RejectReason::Malformed);
  CHECK(plan_reason(field(3, Bytes{std::byte{8}, std::byte{9}})) ==
        RejectReason::Unsupported);

  // The same for a slice, in the reply to a PULL.
  const auto from = field(1, field(2, {}));
  const auto entry = Bytes{std::byte{8}, std::byte{1}, std::byte{16}, std::byte{1}};
  const auto slice_reason = [](const Bytes& slice) {
    return rejected_as([&] {
      (void)decode_reply<PullRequest>(
          sealed(field(4, field(1, field(5, slice)))));
    });
  };
  CHECK(slice_reason(from + field(2, entry)) == std::nullopt);
  CHECK(slice_reason(from + field(2, entry) + later) ==
        RejectReason::Unsupported);
  CHECK(slice_reason(from + field(2, entry + later)) ==
        RejectReason::Unsupported);
  CHECK(slice_reason(from + field(2, Bytes{std::byte{16}, std::byte{9}})) ==
        RejectReason::Unsupported);
  CHECK(slice_reason(field(1, field(2, {}) + later)) ==
        RejectReason::Unsupported);
  CHECK(slice_reason(field(1, field(2, later))) == RejectReason::Unsupported);
  CHECK(slice_reason(field(2, entry)) == RejectReason::Malformed);
  CHECK(slice_reason(field(1, {}) + field(2, entry)) ==
        RejectReason::Malformed);
}

TEST_CASE("Cluster wire: a reply is read only as the answer to its request") {
  const auto reply = encode(ReplyMessage<CommitRequest>{
      3, PlanOutcome{Outcome::Committed, kAt}});
  CHECK_NOTHROW(decode_reply<CommitRequest>(reply));
  CHECK_THROWS_AS(decode_reply<SettleRequest>(reply), WireError);
  CHECK_THROWS_AS(decode_reply<CommitRequest>({}), WireError);
  // No reply is read as the answer to another kind of request.
  for_each_reply([]<typename R>(const ReplyMessage<R>& r) {
    if (std::holds_alternative<Refusal>(r.body)) return;
    const auto message = encode(r);
    const auto other = [&]<typename Q>(std::type_identity<Q>) {
      if constexpr (!std::is_same_v<Q, R>)
        CHECK_THROWS_AS(decode_reply<Q>(message), WireError);
    };
    [&]<typename... Qs>(std::type_identity<std::variant<Qs...>>) {
      (other(std::type_identity<Qs>{}), ...);
    }(std::type_identity<Request>{});
  });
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

TEST_CASE("Cluster wire: a history ascends and ends at its position") {
  const auto message = [](std::vector<ChangeMarker> markers) {
    return encode(RequestMessage{3, RewindInfoRequest{9, std::move(markers)}});
  };
  CHECK_NOTHROW(message({}));
  CHECK_NOTHROW(message({{1, 5}, {9, 4}}));
  CHECK_THROWS_AS(message({{10, 5}}), std::invalid_argument);
  CHECK_THROWS_AS(message({{2, 5}, {1, 6}}), std::invalid_argument);
  CHECK_THROWS_AS(message({{2, 5}, {2, 6}}), std::invalid_argument);
  CHECK_THROWS_AS(encode(ReplyMessage<PromiseRequest>{
                      3, PromiseReply{true, 9, {{10, 5}}}}),
                  std::invalid_argument);
  // The same to a reader: durable_sequence 9, and a marker at 10.
  const auto history = [](std::uint8_t since) {
    return field(5, Bytes{std::byte{8}, std::byte{9}} +
                        field(2, Bytes{std::byte{8}, std::byte{since}}));
  };
  CHECK_NOTHROW(decode_request(sealed(history(9))));
  CHECK_THROWS_AS(decode_request(sealed(history(10))), WireError);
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
  WritePlan based{5, kMarker, SizeLimits{100, 100}};
  based.put(bytes(std::string(50, 'k')), {});
  CHECK_THROWS_AS(decode_plan(encode_plan(based), SizeLimits{49, 60}),
                  std::invalid_argument);
}

TEST_CASE("Cluster wire: bytes that are no plan are refused") {
  const auto decode = [](const Bytes& b) { (void)decode_plan(b, {}); };
  const auto guard = [](std::uint8_t kind, std::string_view key) {
    return field(3, Bytes{std::byte{8}, std::byte{kind}} + field(2, view(key)));
  };
  const auto base = field(1, field(2, {}));
  const auto range = field(4, field(1, view("a")) + field(2, view("b")));
  CHECK_NOTHROW(decode({}));
  CHECK_THROWS_AS(decode(bytes("\x12\x7f")), WireError);  // cut short
  // Guards in order, in reverse, and twice.
  CHECK_NOTHROW(decode(guard(2, "a") + guard(2, "b")));
  CHECK_THROWS_AS(decode(guard(2, "b") + guard(2, "a")), WireError);
  CHECK_THROWS_AS(decode(guard(2, "a") + guard(2, "a")), WireError);
  // Guards that need a base, with and without one.
  CHECK_NOTHROW(decode(base + guard(3, "a") + range));
  CHECK_THROWS_AS(decode(guard(3, "a")), WireError);
  CHECK_THROWS_AS(decode(range), WireError);
  // A range that is empty is refused by WritePlan.
  CHECK_THROWS_AS(
      decode(base + field(4, field(1, view("a")) + field(2, view("a")))),
      std::invalid_argument);
}

TEST_CASE("Cluster wire: a slice takes the engine's entry types only") {
  Slice slice;
  CHECK_THROWS_AS(slice.add({1, static_cast<EntryType>(0), view("k"), {}}),
                  std::invalid_argument);
  CHECK_THROWS_AS(slice.add({1, static_cast<EntryType>(7), view("k"), {}}),
                  std::invalid_argument);
  CHECK(slice.empty());
  const auto all = {EntryType::Put,      EntryType::Delete,
                    EntryType::BulkBegin, EntryType::BulkEnd,
                    EntryType::RangeDel, EntryType::ChangeMarker};
  std::uint64_t sequence = 0;
  for (const auto type : all) slice.add({++sequence, type, view("k"), view("v")});
  const ReplyMessage<PullRequest> reply{
      1, PullReply{PullAccepted{0, 0, 0, 1, slice}}};
  CHECK(read_reply<PullRequest>(encode(reply)) == reply);
  const auto entries = slice.entries();
  REQUIRE(entries.size() == all.size());
  CHECK(std::ranges::equal(entries, all, {}, &DataEntryView::entry_type));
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

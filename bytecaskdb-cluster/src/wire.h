// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The bytes of every message between the nodes of a cluster and its
// controller. docs/implementation_design.md has the format, and what a reply,
// a refusal and a rejection each mean. Internal to the package.

#pragma once

#include <bytecask_cluster.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

namespace bytecask::cluster::wire {

// The versions this release speaks.
inline constexpr std::uint8_t kOldestVersion = 1;
inline constexpr std::uint8_t kNewestVersion = 1;

enum class Kind : std::uint8_t {
  Promise = 1,
  Confirm = 2,
  Pull = 3,
  RewindInfo = 4,
  Open = 5,
  Commit = 6,
  Settle = 7,
  CatchUp = 8,
  Drain = 9,
};

// Why a request was not taken. Whatever the reason, nothing was done for it,
// and nothing will be: a node that cannot say so sends no bytes instead. A
// refused SETTLE says nothing of the plan, and NotReady and NoData
// do not settle it.
enum class Refusal : std::uint8_t {
  HigherTerm = 1,
  NotLeading = 2,
  NotMember = 3,
  NoData = 4,
  NotReady = 5,
  NoSession = 6,
  BadTarget = 7,
};

enum class RejectReason : std::uint8_t { Version = 1, Malformed = 2 };

// The answer to a request the receiver could not read. Every version of a node
// can read this one. Nothing was done, as for a Refusal.
struct Rejection {
  RejectReason reason{RejectReason::Malformed};
  std::uint8_t oldest{kOldestVersion};
  std::uint8_t newest{kNewestVersion};
  friend auto operator==(const Rejection&, const Rejection&) noexcept
      -> bool = default;
};

// Bytes that no encoder of this release writes. For a request, rejection() is
// what to answer; a reply that throws this counts as lost.
class WireError : public std::runtime_error {
public:
  explicit WireError(const std::string& what,
                     RejectReason reason = RejectReason::Malformed);
  WireError(const WireError&) = default;
  auto operator=(const WireError&) -> WireError& = default;
  ~WireError() override;
  [[nodiscard]] auto rejection() const noexcept -> Rejection {
    return Rejection{reason_};
  }

private:
  RejectReason reason_;
};

// ---------------------------------------------------------------------------
// Plans
// ---------------------------------------------------------------------------

// The plan, with a Snapshot base as that snapshot's sequence and marker. The
// size of the result is what NodeOptions::max_plan_bytes bounds.
[[nodiscard]] auto encode_plan(const WritePlan& plan) -> Bytes;
[[nodiscard]] auto encoded_size(const WritePlan& plan) -> std::size_t;

// Rebuilds the plan through WritePlan's public calls, so they check it as they
// check a local one: a key or value over `limits`, or a range that is empty,
// throws std::invalid_argument. Throws WireError for bytes that are no plan.
[[nodiscard]] auto decode_plan(BytesView encoded, SizeLimits limits)
    -> WritePlan;

// ---------------------------------------------------------------------------
// Slices
// ---------------------------------------------------------------------------

// The entries of one DB::changes_since, for one DB::ingest. Holds them
// encoded: entries read from a ChangeBatch are valid only until the next one.
class Slice {
public:
  ChangeHeader header{};

  Slice() = default;
  explicit Slice(ChangeHeader h) : header{h} {}
  // Throws WireError if `encoded` is not whole entries.
  Slice(ChangeHeader h, Bytes encoded);

  void add(const DataEntryView& entry);
  // Spans borrow from the Slice; valid until it is changed or destroyed.
  [[nodiscard]] auto entries() const -> std::vector<DataEntryView>;
  [[nodiscard]] auto encoded() const noexcept -> const Bytes& {
    return encoded_;
  }
  [[nodiscard]] auto empty() const noexcept -> bool { return encoded_.empty(); }

private:
  Bytes encoded_;
};

// ---------------------------------------------------------------------------
// Messages. fields() names the members in the order they are written. Reading
// and writing both go by it.
// ---------------------------------------------------------------------------

// A node's own position and its history: ascending, none above
// `durable_sequence`. DB::markers() may return such markers; the sender drops
// them.
[[nodiscard]] auto valid_history(std::uint64_t durable_sequence,
                                 const std::vector<ChangeMarker>& markers) noexcept
    -> bool;

struct PromiseReply {
  bool can_lead{false};
  std::uint64_t durable_sequence{0};
  std::vector<ChangeMarker> markers;
  [[nodiscard]] auto valid() const noexcept -> bool {
    return valid_history(durable_sequence, markers);
  }
  static auto fields(auto& m) {
    return std::tie(m.can_lead, m.durable_sequence, m.markers);
  }
};

struct PromiseRequest {
  using Reply = PromiseReply;
  static constexpr Kind kKind = Kind::Promise;
  static auto fields(auto&) { return std::tie(); }
};

struct ConfirmReply {
  std::uint64_t nonce{0};
  static auto fields(auto& m) { return std::tie(m.nonce); }
};

struct ConfirmRequest {
  using Reply = ConfirmReply;
  static constexpr Kind kKind = Kind::Confirm;
  std::uint64_t nonce{0};
  static auto fields(auto& m) { return std::tie(m.nonce); }
};

struct PullAccepted {
  std::uint64_t committed{0};
  std::uint64_t vacuum_bound{0};
  std::uint64_t leader_marker_sequence{0};
  std::uint64_t reply_token{0};
  Slice slice;
  static auto fields(auto& m) {
    return std::tie(m.committed, m.vacuum_bound, m.leader_marker_sequence,
                    m.reply_token, m.slice);
  }
};

// The leader took no report from this pull. What the node does next:
enum class PullDenied : std::uint8_t {
  Forked,        // rewind, or copy
  CopyNeeded,    // copy: it is being added, or it is below what it reported
                 // or what the leader still has
  LimitsTooLow,  // stop: its size limits are below the leader's
};

using PullReply = std::variant<PullAccepted, PullDenied>;

struct PullRequest {
  using Reply = PullReply;
  static constexpr Kind kKind = Kind::Pull;
  Position at;
  std::uint64_t max_bytes{0};
  std::uint64_t last_committed{0};
  std::uint64_t last_vacuum_bound{0};
  std::uint64_t echo_token{0};
  std::uint32_t max_key_bytes{0};
  std::uint32_t max_value_bytes{0};
  std::uint64_t max_plan_bytes{0};
  static auto fields(auto& m) {
    return std::tie(m.at, m.max_bytes, m.last_committed, m.last_vacuum_bound,
                    m.echo_token, m.max_key_bytes, m.max_value_bytes,
                    m.max_plan_bytes);
  }
};

struct RewindInfoReply {
  Position common;        // the last position both histories hold
  bool can_serve{false};  // the leader still has every entry above it
  static auto fields(auto& m) { return std::tie(m.common, m.can_serve); }
};

struct RewindInfoRequest {
  using Reply = RewindInfoReply;
  static constexpr Kind kKind = Kind::RewindInfo;
  std::uint64_t durable_sequence{0};
  std::vector<ChangeMarker> markers;
  [[nodiscard]] auto valid() const noexcept -> bool {
    return valid_history(durable_sequence, markers);
  }
  static auto fields(auto& m) {
    return std::tie(m.durable_sequence, m.markers);
  }
};

struct Opened {
  static auto fields(auto&) { return std::tie(); }
};

// The node has another session open, which its next OPEN has to name.
struct OtherSession {
  std::uint64_t current{0};
  static auto fields(auto& m) { return std::tie(m.current); }
};

using OpenReply = std::variant<Opened, OtherSession>;

struct OpenRequest {
  using Reply = OpenReply;
  static constexpr Kind kKind = Kind::Open;
  std::uint64_t session{0};
  std::optional<std::uint64_t> replaces;
  static auto fields(auto& m) { return std::tie(m.session, m.replaces); }
};

// What became of a plan. CommitReply without `here`, which only the calling
// node can say.
struct PlanOutcome {
  Outcome outcome{Outcome::Unknown};
  std::optional<Position> at;
  // Committed, Conflict and TooOld have a position, NotApplied has none.
  [[nodiscard]] auto valid() const noexcept -> bool;
  static auto fields(auto& m) { return std::tie(m.outcome, m.at); }
};

struct CommitRequest {
  using Reply = PlanOutcome;
  static constexpr Kind kKind = Kind::Commit;
  std::uint64_t session{0};
  std::uint64_t request{0};
  Ack ack{Ack::Caller};
  Bytes plan;  // encode_plan's
  static auto fields(auto& m) {
    return std::tie(m.session, m.request, m.ack, m.plan);
  }
};

struct SettleRequest {
  using Reply = PlanOutcome;
  static constexpr Kind kKind = Kind::Settle;
  std::uint64_t session{0};
  std::uint64_t request{0};
  static auto fields(auto& m) { return std::tie(m.session, m.request); }
};

struct CatchUpReply {
  Position at;
  static auto fields(auto& m) { return std::tie(m.at); }
};

struct CatchUpRequest {
  using Reply = CatchUpReply;
  static constexpr Kind kKind = Kind::CatchUp;
  std::uint64_t session{0};
  static auto fields(auto& m) { return std::tie(m.session); }
};

struct DrainReply {
  std::uint64_t drain_ttl_ms{0};
  static auto fields(auto& m) { return std::tie(m.drain_ttl_ms); }
};

struct DrainRequest {
  using Reply = DrainReply;
  static constexpr Kind kKind = Kind::Drain;
  std::string target;
  static auto fields(auto& m) { return std::tie(m.target); }
};

using Request =
    std::variant<PromiseRequest, ConfirmRequest, PullRequest, RewindInfoRequest,
                 OpenRequest, CommitRequest, SettleRequest, CatchUpRequest,
                 DrainRequest>;

// ---------------------------------------------------------------------------
// Envelopes
// ---------------------------------------------------------------------------

struct RequestMessage {
  std::uint64_t term{0};
  Request body;
};

// The reply to a request of type R. `term` is the receiver's.
template <typename R>
struct ReplyMessage {
  std::uint64_t term{0};
  std::variant<typename R::Reply, Refusal> body;
};

// Encoding throws std::invalid_argument for a message that no decoder would
// take, such as a PlanOutcome that is not valid().
[[nodiscard]] auto encode(const RequestMessage& message) -> Bytes;
template <typename R>
[[nodiscard]] auto encode(const ReplyMessage<R>& message) -> Bytes;
[[nodiscard]] auto encode(const Rejection& rejection) -> Bytes;

// Throws WireError.
[[nodiscard]] auto decode_request(BytesView bytes) -> RequestMessage;
// The reply to a request of type R, or that the receiver could not read it.
// Throws WireError, also for no bytes at all.
template <typename R>
[[nodiscard]] auto decode_reply(BytesView bytes)
    -> std::variant<ReplyMessage<R>, Rejection>;

// The two templates above exist for the types in Request, in wire.cpp.
#define BYTECASK_CLUSTER_REPLY(PREFIX, R)                          \
  PREFIX template auto encode<R>(const ReplyMessage<R>&) -> Bytes; \
  PREFIX template auto decode_reply<R>(BytesView)                  \
      -> std::variant<ReplyMessage<R>, Rejection>;
#define BYTECASK_CLUSTER_REPLIES(PREFIX)            \
  BYTECASK_CLUSTER_REPLY(PREFIX, PromiseRequest)    \
  BYTECASK_CLUSTER_REPLY(PREFIX, ConfirmRequest)    \
  BYTECASK_CLUSTER_REPLY(PREFIX, PullRequest)       \
  BYTECASK_CLUSTER_REPLY(PREFIX, RewindInfoRequest) \
  BYTECASK_CLUSTER_REPLY(PREFIX, OpenRequest)       \
  BYTECASK_CLUSTER_REPLY(PREFIX, CommitRequest)     \
  BYTECASK_CLUSTER_REPLY(PREFIX, SettleRequest)     \
  BYTECASK_CLUSTER_REPLY(PREFIX, CatchUpRequest)    \
  BYTECASK_CLUSTER_REPLY(PREFIX, DrainRequest)
BYTECASK_CLUSTER_REPLIES(extern)

}  // namespace bytecask::cluster::wire

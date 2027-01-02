// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The messages between the nodes of a cluster and its controller, and their
// bytes. proto/cluster.proto is their schema; no other code sees what is
// generated from it. docs/implementation_design.md says what a reply, a refusal
// and a rejection each mean. Internal to the package.

module;

#include <bytecask_cluster.hpp>
#include <cluster.pb.h>
#include <crc32c/crc32c.h>
#include <google/protobuf/arena.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

export module bytecask.cluster.wire;

export namespace bytecask::cluster::wire {

// Why a request was not taken. Whatever the reason, nothing was done for it,
// and nothing will be: a node that cannot say so sends no bytes instead. A
// refused SETTLE says nothing of the plan, and NotReady and NoData
// do not settle it.
enum class Refusal : std::uint8_t {
  HigherTerm,
  NotLeading,
  NotMember,
  NoData,
  NotReady,
  NoSession,
  BadTarget,
};

enum class RejectReason : std::uint8_t {
  Unsupported,  // a kind of request or a value that this release does not know
  Malformed,
};

// The answer to a request the receiver could not read. Nothing was done, as for
// a Refusal.
struct Rejection {
  RejectReason reason{RejectReason::Malformed};
  friend auto operator==(const Rejection&, const Rejection&) noexcept
      -> bool = default;
};

// Bytes that are no message this release can read. For a request, rejection() is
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

// Rebuilds the plan through WritePlan's public calls, so they check it as they
// check a local one: a key or value over `limits`, or a range that is empty,
// throws std::invalid_argument. Throws WireError for bytes that are no plan.
[[nodiscard]] auto decode_plan(BytesView encoded, SizeLimits limits)
    -> WritePlan;

// ---------------------------------------------------------------------------
// Slices
// ---------------------------------------------------------------------------

// The entries of one DB::changes_since, for one DB::ingest. Holds a copy of
// them: entries read from a ChangeBatch are valid only until the next one.
class Slice {
public:
  ChangeHeader header{};

  Slice() = default;
  explicit Slice(ChangeHeader h) : header{h} {}

  void add(const DataEntryView& entry);
  // Spans borrow from the Slice; valid until it is changed or destroyed.
  [[nodiscard]] auto entries() const -> std::vector<DataEntryView>;
  [[nodiscard]] auto empty() const noexcept -> bool { return items_.empty(); }
  [[nodiscard]] friend auto operator==(const Slice& a, const Slice& b) -> bool {
    return a.header.from_sequence == b.header.from_sequence &&
           a.header.marker == b.header.marker && a.items_ == b.items_ &&
           a.bytes_ == b.bytes_;
  }

private:
  // Its key and then its value are in bytes_, after those of the item before.
  struct Item {
    std::uint64_t sequence;
    EntryType type;
    std::size_t key_size;
    std::size_t value_size;
    friend auto operator==(const Item&, const Item&) noexcept -> bool = default;
  };
  std::vector<Item> items_;
  Bytes bytes_;
};

// ---------------------------------------------------------------------------
// Messages. valid() says what the schema cannot.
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
  friend auto operator==(const PromiseReply&, const PromiseReply&)
      -> bool = default;
};

struct PromiseRequest {
  using Reply = PromiseReply;
  friend auto operator==(const PromiseRequest&, const PromiseRequest&)
      -> bool = default;
};

struct ConfirmReply {
  std::uint64_t nonce{0};
  friend auto operator==(const ConfirmReply&, const ConfirmReply&)
      -> bool = default;
};

struct ConfirmRequest {
  using Reply = ConfirmReply;
  std::uint64_t nonce{0};
  friend auto operator==(const ConfirmRequest&, const ConfirmRequest&)
      -> bool = default;
};

struct PullAccepted {
  std::uint64_t committed{0};
  std::uint64_t vacuum_bound{0};
  std::uint64_t leader_marker_sequence{0};
  std::uint64_t reply_token{0};
  Slice slice;
  friend auto operator==(const PullAccepted&, const PullAccepted&)
      -> bool = default;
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
  Position at;
  std::uint64_t max_bytes{0};
  std::uint64_t last_committed{0};
  std::uint64_t last_vacuum_bound{0};
  std::uint64_t echo_token{0};
  std::uint32_t max_key_bytes{0};
  std::uint32_t max_value_bytes{0};
  std::uint64_t max_plan_bytes{0};
  friend auto operator==(const PullRequest&, const PullRequest&)
      -> bool = default;
};

struct RewindInfoReply {
  Position common;        // the last position both histories hold
  bool can_serve{false};  // the leader still has every entry above it
  friend auto operator==(const RewindInfoReply&, const RewindInfoReply&)
      -> bool = default;
};

struct RewindInfoRequest {
  using Reply = RewindInfoReply;
  std::uint64_t durable_sequence{0};
  std::vector<ChangeMarker> markers;
  [[nodiscard]] auto valid() const noexcept -> bool {
    return valid_history(durable_sequence, markers);
  }
  friend auto operator==(const RewindInfoRequest&, const RewindInfoRequest&)
      -> bool = default;
};

struct Opened {
  friend auto operator==(const Opened&, const Opened&)
      -> bool = default;
};

// The node has another session open, which its next OPEN has to name.
struct OtherSession {
  std::uint64_t current{0};
  friend auto operator==(const OtherSession&, const OtherSession&)
      -> bool = default;
};

using OpenReply = std::variant<Opened, OtherSession>;

struct OpenRequest {
  using Reply = OpenReply;
  std::uint64_t session{0};
  std::optional<std::uint64_t> replaces;
  friend auto operator==(const OpenRequest&, const OpenRequest&)
      -> bool = default;
};

// What became of a plan. CommitReply without `here`, which only the calling
// node can say.
struct PlanOutcome {
  Outcome outcome{Outcome::Unknown};
  std::optional<Position> at;
  // Committed, Conflict and TooOld have a position, NotApplied has none.
  [[nodiscard]] auto valid() const noexcept -> bool;
  friend auto operator==(const PlanOutcome&, const PlanOutcome&)
      -> bool = default;
};

struct CommitRequest {
  using Reply = PlanOutcome;
  std::uint64_t session{0};
  std::uint64_t request{0};
  Ack ack{Ack::Caller};
  Bytes plan;  // encode_plan's
  friend auto operator==(const CommitRequest&, const CommitRequest&)
      -> bool = default;
};

struct SettleRequest {
  using Reply = PlanOutcome;
  std::uint64_t session{0};
  std::uint64_t request{0};
  friend auto operator==(const SettleRequest&, const SettleRequest&)
      -> bool = default;
};

struct CatchUpReply {
  Position at;
  friend auto operator==(const CatchUpReply&, const CatchUpReply&)
      -> bool = default;
};

struct CatchUpRequest {
  using Reply = CatchUpReply;
  std::uint64_t session{0};
  friend auto operator==(const CatchUpRequest&, const CatchUpRequest&)
      -> bool = default;
};

struct DrainReply {
  std::uint64_t drain_ttl_ms{0};
  friend auto operator==(const DrainReply&, const DrainReply&)
      -> bool = default;
};

struct DrainRequest {
  using Reply = DrainReply;
  std::string target;
  friend auto operator==(const DrainRequest&, const DrainRequest&)
      -> bool = default;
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
  friend auto operator==(const RequestMessage&, const RequestMessage&)
      -> bool = default;
};

// The reply to a request of type R. `term` is the receiver's.
template <typename R>
struct ReplyMessage {
  std::uint64_t term{0};
  std::variant<typename R::Reply, Refusal> body;
  friend auto operator==(const ReplyMessage&, const ReplyMessage&)
      -> bool = default;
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

}  // namespace bytecask::cluster::wire


namespace bytecask::cluster::wire {

namespace {

namespace pb = ::bytecask::cluster::v1;

auto as_chars(BytesView b) -> std::string_view {
  return {reinterpret_cast<const char*>(b.data()), b.size()};
}
auto as_bytes_view(std::string_view s) -> BytesView {
  return std::as_bytes(std::span{s.data(), s.size()});
}

// ---------------------------------------------------------------------------
// Enumerations: each of ours beside the schema's.
// ---------------------------------------------------------------------------

constexpr std::array kRefusals{
    std::pair{Refusal::HigherTerm, pb::REFUSAL_HIGHER_TERM},
    std::pair{Refusal::NotLeading, pb::REFUSAL_NOT_LEADING},
    std::pair{Refusal::NotMember, pb::REFUSAL_NOT_MEMBER},
    std::pair{Refusal::NoData, pb::REFUSAL_NO_DATA},
    std::pair{Refusal::NotReady, pb::REFUSAL_NOT_READY},
    std::pair{Refusal::NoSession, pb::REFUSAL_NO_SESSION},
    std::pair{Refusal::BadTarget, pb::REFUSAL_BAD_TARGET},
};
constexpr std::array kRejections{
    std::pair{RejectReason::Unsupported, pb::REJECTION_UNSUPPORTED},
    std::pair{RejectReason::Malformed, pb::REJECTION_MALFORMED},
};
constexpr std::array kPullDenials{
    std::pair{PullDenied::Forked, pb::PULL_DENIED_FORKED},
    std::pair{PullDenied::CopyNeeded, pb::PULL_DENIED_COPY_NEEDED},
    std::pair{PullDenied::LimitsTooLow, pb::PULL_DENIED_LIMITS_TOO_LOW},
};
constexpr std::array kAcks{
    std::pair{Ack::Caller, pb::ACK_CALLER},
    std::pair{Ack::Majority, pb::ACK_MAJORITY},
};
constexpr std::array kOutcomes{
    std::pair{Outcome::Committed, pb::OUTCOME_COMMITTED},
    std::pair{Outcome::Conflict, pb::OUTCOME_CONFLICT},
    std::pair{Outcome::TooOld, pb::OUTCOME_TOO_OLD},
    std::pair{Outcome::NotApplied, pb::OUTCOME_NOT_APPLIED},
    std::pair{Outcome::Unknown, pb::OUTCOME_UNKNOWN},
};
constexpr std::array kGuardKinds{
    std::pair{GuardKind::Present, pb::GUARD_KIND_PRESENT},
    std::pair{GuardKind::Absent, pb::GUARD_KIND_ABSENT},
    std::pair{GuardKind::Unchanged, pb::GUARD_KIND_UNCHANGED},
};
constexpr std::array kEntryTypes{
    std::pair{EntryType::Put, pb::ENTRY_TYPE_PUT},
    std::pair{EntryType::Delete, pb::ENTRY_TYPE_DELETE},
    std::pair{EntryType::BulkBegin, pb::ENTRY_TYPE_BULK_BEGIN},
    std::pair{EntryType::BulkEnd, pb::ENTRY_TYPE_BULK_END},
    std::pair{EntryType::RangeDel, pb::ENTRY_TYPE_RANGE_DEL},
    std::pair{EntryType::ChangeMarker, pb::ENTRY_TYPE_CHANGE_MARKER},
};

template <typename Ours, typename Theirs, std::size_t N>
auto to_wire(const std::array<std::pair<Ours, Theirs>, N>& names, Ours v)
    -> Theirs {
  for (const auto& [ours, theirs] : names)
    if (ours == v) return theirs;
  throw std::invalid_argument{"cluster message: no such enumerator"};
}
template <typename Ours, typename Theirs, std::size_t N>
auto from_wire(const std::array<std::pair<Ours, Theirs>, N>& names, Theirs v)
    -> Ours {
  for (const auto& [ours, theirs] : names)
    if (theirs == v) return ours;
  throw WireError{"cluster message: unknown value", RejectReason::Unsupported};
}

// ---------------------------------------------------------------------------
// What decoding checks besides the schema
// ---------------------------------------------------------------------------

// Our encoder writes every message field that is not optional, also when all
// of it is zero.
void require_field(bool there) {
  if (!there) throw WireError{"cluster message: a field is missing"};
}

template <typename T>
void check_to_write(const T& m) {
  if (!m.valid())
    throw std::invalid_argument{"cluster message: fields disagree"};
}
template <typename T>
auto checked(T m) -> T {
  if (!m.valid()) throw WireError{"cluster message: fields disagree"};
  return m;
}

// Plans and slices are taken whole or not at all: to leave out a field that a
// later release added could write something else than what was asked for.
void refuse_unknown_fields(const auto& m) {
  if (!m.unknown_fields().empty())
    throw WireError{"cluster message: unknown field",
                    RejectReason::Unsupported};
}

// ---------------------------------------------------------------------------
// Positions and histories
// ---------------------------------------------------------------------------

void write(const ChangeMarker& m, pb::Marker& out) {
  out.set_since_sequence(m.since_sequence);
  out.set_id(m.id);
}
auto read(const pb::Marker& m) -> ChangeMarker {
  return {m.since_sequence(), m.id()};
}

void write(const Position& p, pb::Position& out) {
  out.set_sequence(p.sequence);
  write(p.marker, *out.mutable_marker());
}
auto read(const pb::Position& p) -> Position {
  require_field(p.has_marker());
  return {p.sequence(), read(p.marker())};
}

// As part of a plan or a slice.
auto read_whole(const pb::Position& p) -> Position {
  refuse_unknown_fields(p);
  refuse_unknown_fields(p.marker());
  return read(p);
}

void write(const std::vector<ChangeMarker>& markers, auto& out) {
  for (const auto& m : markers) write(m, *out.add_markers());
}
auto read_markers(const auto& m) -> std::vector<ChangeMarker> {
  std::vector<ChangeMarker> out;
  for (const auto& marker : m.markers()) out.push_back(read(marker));
  return out;
}

// ---------------------------------------------------------------------------
// Slices
// ---------------------------------------------------------------------------

void write(const Slice& s, pb::Slice& out) {
  write(Position{s.header.from_sequence, s.header.marker}, *out.mutable_from());
  const auto entries = s.entries();
  for (const auto& e : entries) {
    auto& entry = *out.add_entries();
    entry.set_sequence(e.sequence);
    entry.set_type(to_wire(kEntryTypes, e.entry_type));
    entry.set_key(as_chars(e.key));
    entry.set_value(as_chars(e.value));
  }
}
auto read(const pb::Slice& s) -> Slice {
  refuse_unknown_fields(s);
  require_field(s.has_from());
  const auto from = read_whole(s.from());
  Slice out{ChangeHeader{from.marker, from.sequence}};
  for (const auto& e : s.entries()) {
    refuse_unknown_fields(e);
    out.add({e.sequence(), from_wire(kEntryTypes, e.type()),
             as_bytes_view(e.key()), as_bytes_view(e.value())});
  }
  return out;
}

// ---------------------------------------------------------------------------
// Requests: one write() and one read() for each, and the same for its reply,
// whose place in pb::Reply goes by the type of the request.
// ---------------------------------------------------------------------------

template <typename R>
using As = std::type_identity<R>;

void write(const PromiseRequest&, pb::Request& out) { out.mutable_promise(); }
auto read(const pb::PromiseRequest&) -> PromiseRequest { return {}; }
void write(As<PromiseRequest>, const PromiseReply& r, pb::Reply& out) {
  check_to_write(r);
  auto& m = *out.mutable_promise();
  m.set_can_lead(r.can_lead);
  m.set_durable_sequence(r.durable_sequence);
  write(r.markers, m);
}
auto read(As<PromiseRequest>, const pb::Reply& in) -> PromiseReply {
  require_field(in.has_promise());
  const auto& m = in.promise();
  return checked(
      PromiseReply{m.can_lead(), m.durable_sequence(), read_markers(m)});
}

void write(const ConfirmRequest& r, pb::Request& out) {
  out.mutable_confirm()->set_nonce(r.nonce);
}
auto read(const pb::ConfirmRequest& m) -> ConfirmRequest {
  return {m.nonce()};
}
void write(As<ConfirmRequest>, const ConfirmReply& r, pb::Reply& out) {
  out.mutable_confirm()->set_nonce(r.nonce);
}
auto read(As<ConfirmRequest>, const pb::Reply& in) -> ConfirmReply {
  require_field(in.has_confirm());
  return {in.confirm().nonce()};
}

void write(const PullRequest& r, pb::Request& out) {
  auto& m = *out.mutable_pull();
  write(r.at, *m.mutable_at());
  m.set_max_bytes(r.max_bytes);
  m.set_last_committed(r.last_committed);
  m.set_last_vacuum_bound(r.last_vacuum_bound);
  m.set_echo_token(r.echo_token);
  m.set_max_key_bytes(r.max_key_bytes);
  m.set_max_value_bytes(r.max_value_bytes);
  m.set_max_plan_bytes(r.max_plan_bytes);
}
auto read(const pb::PullRequest& m) -> PullRequest {
  require_field(m.has_at());
  return {.at = read(m.at()),
          .max_bytes = m.max_bytes(),
          .last_committed = m.last_committed(),
          .last_vacuum_bound = m.last_vacuum_bound(),
          .echo_token = m.echo_token(),
          .max_key_bytes = m.max_key_bytes(),
          .max_value_bytes = m.max_value_bytes(),
          .max_plan_bytes = m.max_plan_bytes()};
}
void write(As<PullRequest>, const PullReply& r, pb::Reply& out) {
  auto& m = *out.mutable_pull();
  if (const auto* denied = std::get_if<PullDenied>(&r)) {
    m.set_denied(to_wire(kPullDenials, *denied));
    return;
  }
  const auto& accepted = std::get<PullAccepted>(r);
  auto& a = *m.mutable_accepted();
  a.set_committed(accepted.committed);
  a.set_vacuum_bound(accepted.vacuum_bound);
  a.set_leader_marker_sequence(accepted.leader_marker_sequence);
  a.set_reply_token(accepted.reply_token);
  write(accepted.slice, *a.mutable_slice());
}
auto read(As<PullRequest>, const pb::Reply& in) -> PullReply {
  require_field(in.has_pull());
  const auto& m = in.pull();
  if (m.has_denied()) return from_wire(kPullDenials, m.denied());
  require_field(m.has_accepted());
  const auto& a = m.accepted();
  require_field(a.has_slice());
  return PullAccepted{.committed = a.committed(),
                      .vacuum_bound = a.vacuum_bound(),
                      .leader_marker_sequence = a.leader_marker_sequence(),
                      .reply_token = a.reply_token(),
                      .slice = read(a.slice())};
}

void write(const RewindInfoRequest& r, pb::Request& out) {
  check_to_write(r);
  auto& m = *out.mutable_rewind_info();
  m.set_durable_sequence(r.durable_sequence);
  write(r.markers, m);
}
auto read(const pb::RewindInfoRequest& m) -> RewindInfoRequest {
  return checked(RewindInfoRequest{m.durable_sequence(), read_markers(m)});
}
void write(As<RewindInfoRequest>, const RewindInfoReply& r, pb::Reply& out) {
  auto& m = *out.mutable_rewind_info();
  write(r.common, *m.mutable_common());
  m.set_can_serve(r.can_serve);
}
auto read(As<RewindInfoRequest>, const pb::Reply& in) -> RewindInfoReply {
  require_field(in.has_rewind_info() && in.rewind_info().has_common());
  return {read(in.rewind_info().common()), in.rewind_info().can_serve()};
}

void write(const OpenRequest& r, pb::Request& out) {
  auto& m = *out.mutable_open();
  m.set_session(r.session);
  if (r.replaces) m.set_replaces(*r.replaces);
}
auto read(const pb::OpenRequest& m) -> OpenRequest {
  return {m.session(),
          m.has_replaces() ? std::optional{m.replaces()} : std::nullopt};
}
void write(As<OpenRequest>, const OpenReply& r, pb::Reply& out) {
  auto& m = *out.mutable_open();
  if (const auto* other = std::get_if<OtherSession>(&r)) {
    m.set_other_session(other->current);
  } else {
    m.mutable_opened();
  }
}
auto read(As<OpenRequest>, const pb::Reply& in) -> OpenReply {
  require_field(in.has_open());
  if (in.open().has_other_session())
    return OtherSession{in.open().other_session()};
  require_field(in.open().has_opened());
  return Opened{};
}

void write(const PlanOutcome& r, pb::PlanOutcome& out) {
  check_to_write(r);
  out.set_outcome(to_wire(kOutcomes, r.outcome));
  if (r.at) write(*r.at, *out.mutable_at());
}
auto read(const pb::PlanOutcome& m) -> PlanOutcome {
  return checked(
      PlanOutcome{from_wire(kOutcomes, m.outcome()),
                  m.has_at() ? std::optional{read(m.at())} : std::nullopt});
}

void write(const CommitRequest& r, pb::Request& out) {
  auto& m = *out.mutable_commit();
  m.set_session(r.session);
  m.set_request(r.request);
  m.set_ack(to_wire(kAcks, r.ack));
  m.set_plan(as_chars(r.plan));
}
auto read(const pb::CommitRequest& m) -> CommitRequest {
  const auto plan = as_bytes_view(m.plan());
  return {m.session(), m.request(), from_wire(kAcks, m.ack()),
          Bytes{plan.begin(), plan.end()}};
}
void write(As<CommitRequest>, const PlanOutcome& r, pb::Reply& out) {
  write(r, *out.mutable_commit());
}
auto read(As<CommitRequest>, const pb::Reply& in) -> PlanOutcome {
  require_field(in.has_commit());
  return read(in.commit());
}

void write(const SettleRequest& r, pb::Request& out) {
  auto& m = *out.mutable_settle();
  m.set_session(r.session);
  m.set_request(r.request);
}
auto read(const pb::SettleRequest& m) -> SettleRequest {
  return {m.session(), m.request()};
}
void write(As<SettleRequest>, const PlanOutcome& r, pb::Reply& out) {
  write(r, *out.mutable_settle());
}
auto read(As<SettleRequest>, const pb::Reply& in) -> PlanOutcome {
  require_field(in.has_settle());
  return read(in.settle());
}

void write(const CatchUpRequest& r, pb::Request& out) {
  out.mutable_catch_up()->set_session(r.session);
}
auto read(const pb::CatchUpRequest& m) -> CatchUpRequest {
  return {m.session()};
}
void write(As<CatchUpRequest>, const CatchUpReply& r, pb::Reply& out) {
  write(r.at, *out.mutable_catch_up()->mutable_at());
}
auto read(As<CatchUpRequest>, const pb::Reply& in) -> CatchUpReply {
  require_field(in.has_catch_up() && in.catch_up().has_at());
  return {read(in.catch_up().at())};
}

void write(const DrainRequest& r, pb::Request& out) {
  out.mutable_drain()->set_target(r.target);
}
auto read(const pb::DrainRequest& m) -> DrainRequest {
  return {std::string{m.target()}};
}
void write(As<DrainRequest>, const DrainReply& r, pb::Reply& out) {
  out.mutable_drain()->set_drain_ttl_ms(r.drain_ttl_ms);
}
auto read(As<DrainRequest>, const pb::Reply& in) -> DrainReply {
  require_field(in.has_drain());
  return {in.drain().drain_ttl_ms()};
}

// ---------------------------------------------------------------------------
// Bytes
// ---------------------------------------------------------------------------

// Protocol Buffers reads and writes no more than 2 GiB at once.
constexpr std::size_t kMostBytes = std::numeric_limits<int>::max();

// Room for `extra` more bytes after the message.
auto serialize(const google::protobuf::MessageLite& m, std::size_t extra = 0)
    -> Bytes {
  const auto size = m.ByteSizeLong();
  if (size + extra > kMostBytes)
    throw std::invalid_argument{"cluster message: over 2 GiB"};
  Bytes out(size + extra);
  if (!m.SerializeToArray(out.data(), static_cast<int>(size)))
    throw std::invalid_argument{"cluster message: cannot be encoded"};
  return out;
}

void parse(BytesView bytes, google::protobuf::MessageLite& out) {
  if (bytes.size() > kMostBytes ||
      !out.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())))
    throw WireError{"cluster message: not in the schema"};
}

// The checksum is a field of the schema, so that any Protocol Buffers library
// can read the message. It covers the bytes before it, so it is written by hand
// at the end: its number with its wire type, and four bytes.
static_assert(pb::Request::kChecksumFieldNumber == 15);
static_assert(pb::Reply::kChecksumFieldNumber == 15);
constexpr std::byte kChecksumTag{(15U << 3U) | 5U};
constexpr std::size_t kSealSize = 1 + sizeof(std::uint32_t);

auto checksum_of(BytesView bytes) -> std::array<std::byte, 4> {
  const auto chars = as_chars(bytes);
  const auto crc = crc32c::Crc32c(chars.data(), chars.size());
  std::array<std::byte, 4> le{};
  for (std::size_t i = 0; i < le.size(); ++i)
    le[i] = static_cast<std::byte>((crc >> (8U * i)) & 0xFFU);
  return le;
}

auto seal(const google::protobuf::MessageLite& m) -> Bytes {
  auto out = serialize(m, kSealSize);
  const auto body = BytesView{out}.first(out.size() - kSealSize);
  out[body.size()] = kChecksumTag;
  std::ranges::copy(checksum_of(body), out.end() - sizeof(std::uint32_t));
  return out;
}

void unseal(BytesView bytes, google::protobuf::MessageLite& out) {
  if (bytes.size() < kSealSize) throw WireError{"cluster message: cut short"};
  const auto body = bytes.first(bytes.size() - kSealSize);
  const auto end = bytes.last(kSealSize);
  if (end.front() != kChecksumTag ||
      !std::ranges::equal(end.subspan(1), checksum_of(body)))
    throw WireError{"cluster message: wrong checksum"};
  parse(body, out);
}

[[noreturn]] void unknown_kind() {
  throw WireError{"cluster message: unknown kind", RejectReason::Unsupported};
}

auto read_body(const pb::Request& m) -> Request {
  switch (m.body_case()) {
    case pb::Request::kPromise:
      return read(m.promise());
    case pb::Request::kConfirm:
      return read(m.confirm());
    case pb::Request::kPull:
      return read(m.pull());
    case pb::Request::kRewindInfo:
      return read(m.rewind_info());
    case pb::Request::kOpen:
      return read(m.open());
    case pb::Request::kCommit:
      return read(m.commit());
    case pb::Request::kSettle:
      return read(m.settle());
    case pb::Request::kCatchUp:
      return read(m.catch_up());
    case pb::Request::kDrain:
      return read(m.drain());
    case pb::Request::BODY_NOT_SET:
      break;
  }
  unknown_kind();
}

}  // namespace

WireError::WireError(const std::string& what, RejectReason reason)
    : std::runtime_error{what}, reason_{reason} {}
WireError::~WireError() = default;

auto valid_history(std::uint64_t durable_sequence,
                   const std::vector<ChangeMarker>& markers) noexcept -> bool {
  std::optional<std::uint64_t> last;
  for (const auto& m : markers) {
    if (m.since_sequence > durable_sequence) return false;
    if (last && m.since_sequence <= *last) return false;
    last = m.since_sequence;
  }
  return true;
}

auto PlanOutcome::valid() const noexcept -> bool {
  switch (outcome) {
    case Outcome::Committed:
    case Outcome::Conflict:
    case Outcome::TooOld:
      return at.has_value();
    case Outcome::NotApplied:
      return !at.has_value();
    case Outcome::Unknown:
      return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Plans
// ---------------------------------------------------------------------------

auto encode_plan(const WritePlan& plan) -> Bytes {
  google::protobuf::Arena arena;
  auto& out = *google::protobuf::Arena::Create<pb::Plan>(&arena);
  if (const auto sequence = plan.read_sequence())
    write(Position{*sequence, plan.read_marker().value()}, *out.mutable_base());
  for (const auto& op : plan.writes()) {
    auto& w = *out.add_writes();
    switch (op.kind) {
      case WriteOpKind::Put:
        w.mutable_put()->set_key(as_chars(op.key));
        w.mutable_put()->set_value(as_chars(op.value));
        break;
      case WriteOpKind::Del:
        w.set_del(as_chars(op.key));
        break;
      case WriteOpKind::RangeDel:
        w.mutable_del_range()->set_from(as_chars(op.key));
        w.mutable_del_range()->set_to(as_chars(op.value));
        break;
    }
  }
  for (const auto& guard : plan.guards()) {
    auto& g = *out.add_guards();
    g.set_kind(to_wire(kGuardKinds, guard.kind));
    g.set_key(as_chars(guard.key));
  }
  for (const auto& range : plan.range_guards()) {
    auto& r = *out.add_range_guards();
    r.set_from(as_chars(range.from));
    r.set_to(as_chars(range.to));
  }
  return serialize(out);
}

auto decode_plan(BytesView encoded, SizeLimits limits) -> WritePlan {
  google::protobuf::Arena arena;
  auto& in = *google::protobuf::Arena::Create<pb::Plan>(&arena);
  parse(encoded, in);
  refuse_unknown_fields(in);

  const bool has_base = in.has_base();
  auto plan = [&] {
    if (!has_base) return WritePlan{limits};
    const auto base = read_whole(in.base());
    return WritePlan{base.sequence, base.marker, limits};
  }();

  for (const auto& w : in.writes()) {
    refuse_unknown_fields(w);
    switch (w.kind_case()) {
      case pb::Write::kPut:
        refuse_unknown_fields(w.put());
        plan.put(as_bytes_view(w.put().key()), as_bytes_view(w.put().value()));
        break;
      case pb::Write::kDel:
        plan.del(as_bytes_view(w.del()));
        break;
      case pb::Write::kDelRange:
        refuse_unknown_fields(w.del_range());
        plan.del_range(as_bytes_view(w.del_range().from()),
                       as_bytes_view(w.del_range().to()));
        break;
      case pb::Write::KIND_NOT_SET:
        throw WireError{"cluster plan: a write of no kind"};
    }
  }

  std::optional<BytesView> last;
  for (const auto& guard : in.guards()) {
    refuse_unknown_fields(guard);
    const auto key = as_bytes_view(guard.key());
    if (last && !std::ranges::lexicographical_compare(*last, key))
      throw WireError{"cluster plan: guards out of order"};
    last = key;
    switch (from_wire(kGuardKinds, guard.kind())) {
      case GuardKind::Present:
        plan.ensure_present(key);
        break;
      case GuardKind::Absent:
        plan.ensure_absent(key);
        break;
      case GuardKind::Unchanged:
        if (!has_base) throw WireError{"cluster plan: a guard needs a base"};
        plan.ensure_unchanged(key);
        break;
    }
  }

  for (const auto& range : in.range_guards()) {
    refuse_unknown_fields(range);
    if (!has_base) throw WireError{"cluster plan: a range guard needs a base"};
    plan.ensure_range_unchanged(as_bytes_view(range.from()),
                                as_bytes_view(range.to()));
  }
  return plan;
}

// ---------------------------------------------------------------------------
// Slices
// ---------------------------------------------------------------------------

void Slice::add(const DataEntryView& entry) {
  (void)to_wire(kEntryTypes, entry.entry_type);  // throws if it has no name
  const auto whole = bytes_.size();
  try {
    bytes_.insert(bytes_.end(), entry.key.begin(), entry.key.end());
    bytes_.insert(bytes_.end(), entry.value.begin(), entry.value.end());
    items_.push_back({entry.sequence, entry.entry_type, entry.key.size(),
                      entry.value.size()});
  } catch (...) {
    bytes_.resize(whole);
    throw;
  }
}

auto Slice::entries() const -> std::vector<DataEntryView> {
  std::vector<DataEntryView> out;
  out.reserve(items_.size());
  BytesView rest{bytes_};
  for (const auto& item : items_) {
    const auto key = rest.first(item.key_size);
    const auto value = rest.subspan(item.key_size, item.value_size);
    rest = rest.subspan(item.key_size + item.value_size);
    out.push_back({item.sequence, item.type, key, value});
  }
  return out;
}

// ---------------------------------------------------------------------------
// Envelopes
// ---------------------------------------------------------------------------

auto encode(const RequestMessage& message) -> Bytes {
  google::protobuf::Arena arena;
  auto& out = *google::protobuf::Arena::Create<pb::Request>(&arena);
  out.set_term(message.term);
  std::visit([&](const auto& body) { write(body, out); }, message.body);
  return seal(out);
}

auto decode_request(BytesView bytes) -> RequestMessage {
  google::protobuf::Arena arena;
  auto& in = *google::protobuf::Arena::Create<pb::Request>(&arena);
  unseal(bytes, in);
  return {in.term(), read_body(in)};
}

template <typename R>
auto encode(const ReplyMessage<R>& message) -> Bytes {
  google::protobuf::Arena arena;
  auto& out = *google::protobuf::Arena::Create<pb::Reply>(&arena);
  out.set_term(message.term);
  if (const auto* refusal = std::get_if<Refusal>(&message.body)) {
    out.set_refusal(to_wire(kRefusals, *refusal));
  } else {
    write(As<R>{}, std::get<typename R::Reply>(message.body), out);
  }
  return seal(out);
}

auto encode(const Rejection& rejection) -> Bytes {
  pb::Reply out;
  out.set_rejection(to_wire(kRejections, rejection.reason));
  return seal(out);
}

template <typename R>
auto decode_reply(BytesView bytes)
    -> std::variant<ReplyMessage<R>, Rejection> {
  google::protobuf::Arena arena;
  auto& in = *google::protobuf::Arena::Create<pb::Reply>(&arena);
  unseal(bytes, in);
  if (in.has_rejection())
    return Rejection{from_wire(kRejections, in.rejection())};
  if (in.has_refusal())
    return ReplyMessage<R>{in.term(), from_wire(kRefusals, in.refusal())};
  return ReplyMessage<R>{in.term(), read(As<R>{}, in)};
}

// For every type in Request, so that no importer instantiates them.
#define BYTECASK_CLUSTER_REPLY(R)                           \
  template auto encode<R>(const ReplyMessage<R>&) -> Bytes; \
  template auto decode_reply<R>(BytesView)                  \
      -> std::variant<ReplyMessage<R>, Rejection>;
BYTECASK_CLUSTER_REPLY(PromiseRequest)
BYTECASK_CLUSTER_REPLY(ConfirmRequest)
BYTECASK_CLUSTER_REPLY(PullRequest)
BYTECASK_CLUSTER_REPLY(RewindInfoRequest)
BYTECASK_CLUSTER_REPLY(OpenRequest)
BYTECASK_CLUSTER_REPLY(CommitRequest)
BYTECASK_CLUSTER_REPLY(SettleRequest)
BYTECASK_CLUSTER_REPLY(CatchUpRequest)
BYTECASK_CLUSTER_REPLY(DrainRequest)
#undef BYTECASK_CLUSTER_REPLY

}  // namespace bytecask::cluster::wire

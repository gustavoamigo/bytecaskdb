// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The protocol core of a node: every decision of docs/cluster_design.md about
// terms, leading, following and what counts as committed. It does no I/O and has
// no clock, thread or lock: each event returns the actions to take, and the
// result of an action comes back as an event. docs/implementation_design.md, *The
// protocol core*. Internal to the package.
//
// Not here yet: commits and sessions, CONFIRM rounds of a leader, handover,
// membership changes and the copy of a directory.

module;

#include <bytecask_cluster.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

export module bytecask.cluster.core;

import bytecask.cluster.term_record;
import bytecask.cluster.wire;

export namespace bytecask::cluster {

using Time = std::chrono::steady_clock::time_point;
using Millis = std::chrono::milliseconds;
// Names a request that waits for its reply; the shell chooses it.
using Ticket = std::uint64_t;
// Names a request that this node has sent; the core chooses it.
using CallId = std::uint64_t;

// What a node holds: read from one open DB at one moment, under the state lock.
struct Report : Log {
  std::uint64_t vacuum_floor{0};
  [[nodiscard]] auto position() const -> Position;
};

// The marker in force at `sequence`, kOriginMarker before the first.
[[nodiscard]] auto marker_at(const std::vector<ChangeMarker>& markers,
                             std::uint64_t sequence) noexcept -> ChangeMarker;
// The last position that both logs hold.
[[nodiscard]] auto last_common(const Log& a, const Log& b) -> Position;

namespace action {

struct Send {
  CallId call{0};
  std::string to;
  Bytes request;
  Millis timeout{0};
};
// No bytes: the peer takes it as a lost reply.
struct Answer {
  Ticket ticket{0};
  Bytes reply;
};
struct ReadRecord {};
struct SwapRecord {
  std::string version;
  TermRecord next;
};
struct SetMode {
  Mode mode{Mode::Follower};
};
struct Resume {};
// Read a Report, and give it to on_report() under the same hold of the state
// lock.
struct ReadReport {
  std::uint64_t id{0};
};
// The entries above `from` that are durable, up to `max_bytes`.
struct ReadSlice {
  Ticket ticket{0};
  std::uint64_t from{0};
  std::uint64_t max_bytes{0};
};
struct Ingest {
  wire::Slice slice;
  std::uint64_t min_snapshot_sequence{0};
};
// Close the DB, DB::truncate_after(common), and open it again.
struct Rewind {
  Position common;
};
// Make the newest snapshot at or below `sequence` the committed one.
struct Show {
  std::uint64_t sequence{0};
};

}  // namespace action

using Action =
    std::variant<action::Send, action::Answer, action::ReadRecord,
                 action::SwapRecord, action::SetMode, action::Resume,
                 action::ReadReport, action::ReadSlice, action::Ingest,
                 action::Rewind, action::Show>;
using Actions = std::vector<Action>;

struct CoreOptions {
  std::string self;
  SizeLimits limits{};
  std::uint64_t max_plan_bytes{std::uint64_t{64} << 20};
  std::uint64_t max_pull_bytes{std::uint64_t{4} << 20};
  Millis poll_interval{2500};
};

enum class Role : std::uint8_t { Following, Promoting, Leading };

// Why a node does not pull.
enum class Halt : std::uint8_t {
  None,
  NotMember,     // until the record lists it
  LimitsTooLow,  // until it is restarted with other Options, or the next term
  CopyNeeded,    // until a copy replaces its directory, or the next term
};

class Core {
public:
  // `held` is what the directory holds, or nullopt without a database. The engine
  // is open in Mode::Follower.
  Core(CoreOptions options, std::optional<Report> held);

  // The first event. Nothing is sent or answered before the record is read.
  [[nodiscard]] auto start(Time now) -> Actions;
  // At next_deadline() or later.
  [[nodiscard]] auto on_time(Time now) -> Actions;
  [[nodiscard]] auto next_deadline() const -> std::optional<Time>;

  [[nodiscard]] auto on_request(Time now, Ticket ticket, std::string from,
                                wire::RequestMessage message) -> Actions;
  // The peer waits no longer for this one.
  void on_cancel(Ticket ticket);
  // nullopt: NotSent, Lost, or the timeout.
  [[nodiscard]] auto on_reply(Time now, CallId call,
                              std::optional<BytesView> reply) -> Actions;

  [[nodiscard]] auto on_record(Time now, std::optional<TermStore::Entry> entry)
      -> Actions;
  [[nodiscard]] auto on_swapped(Time now, TermStore::Swapped answer) -> Actions;

  // nullopt: the engine threw. `held` is read after the mode was set.
  [[nodiscard]] auto on_mode(Time now, std::optional<Report> held) -> Actions;
  [[nodiscard]] auto on_resumed(Time now, std::optional<Report> held) -> Actions;
  [[nodiscard]] auto on_report(Time now, std::uint64_t id, const Report& held)
      -> Actions;
  // nullopt: the engine threw.
  [[nodiscard]] auto on_slice(Time now, Ticket ticket,
                              std::optional<wire::Slice> slice) -> Actions;
  [[nodiscard]] auto on_ingested(Time now, std::optional<Report> held)
      -> Actions;
  // nullopt: refused, and the old database is open again.
  [[nodiscard]] auto on_rewound(Time now, std::optional<Report> held) -> Actions;
  // The leader's own log is durable up to here. Of a write of this leadership: a
  // promotion waits until every earlier plan has come back.
  [[nodiscard]] auto on_durable(Time now, std::uint64_t sequence) -> Actions;
  // The sequence of the snapshot that is now shown.
  void on_shown(std::uint64_t sequence);
  // A call outside on_mode(), on_resumed() and on_ingested() found the engine
  // degraded.
  [[nodiscard]] auto on_engine_failed(Time now) -> Actions;

  [[nodiscard]] auto term() const noexcept -> std::uint64_t { return term_; }
  [[nodiscard]] auto role() const noexcept -> Role { return role_; }
  [[nodiscard]] auto leader() const noexcept -> const std::string& {
    return record_.record.leader;
  }
  // The leader of this term, with its marker registered: it takes plans.
  [[nodiscard]] auto leads() const noexcept -> bool {
    return role_ == Role::Leading;
  }
  [[nodiscard]] auto committed() const noexcept -> std::uint64_t {
    return committed_;
  }
  // What the shell has shown.
  [[nodiscard]] auto shown() const noexcept -> std::optional<std::uint64_t> {
    return shown_;
  }
  // What vacuum may drop up to: a member may still pull what is above it.
  [[nodiscard]] auto vacuum_bound() const -> std::uint64_t;
  [[nodiscard]] auto halt() const noexcept -> Halt { return halt_; }
  [[nodiscard]] auto degraded() const noexcept -> bool { return degraded_; }

private:
  struct Parked {
    std::string from;
    wire::RequestMessage message;
    // A pull that waits for something to send is answered at this time.
    std::optional<Time> until;
    std::uint64_t report{0};  // the ReadReport it waits for
    bool reading{false};      // the ReadSlice it waits for is under way
  };
  // What the follower does now. One thing at a time.
  enum class Step : std::uint8_t {
    Idle,
    Reading,       // a report for a pull
    Pulling,
    Ingesting,
    ReadingFork,   // a report for a REWIND_INFO
    AskingRewind,
    Rewinding,
  };
  auto take() -> Actions { return std::exchange(out_, {}); }
  template <typename A>
  void act(A a) {
    out_.emplace_back(std::move(a));
  }

  void read_record();
  void adopt();
  void step_down();
  void advance(Time now);  // starts whatever may start now
  void drive_engine(Time now);
  void maybe_promote();
  void maybe_follow(Time now);
  void register_marker();
  void maybe_prune();
  void swap(TermRecord next);

  void dispatch(Time now, Ticket ticket);
  void on_pull(Time now, Ticket ticket, const wire::PullRequest& pull);
  void answer_pulls(Time now);
  void answer_pull(Time now, Ticket ticket, Parked& parked);
  void send_slice(Ticket ticket, wire::Slice slice);
  void drop_earlier(Ticket ticket);
  void recount();

  void on_pull_reply(wire::PullReply reply);
  void on_rewind_reply(const wire::RewindInfoReply& reply);
  template <typename R>
  auto read_reply(Time now, BytesView bytes) -> std::optional<typename R::Reply>;
  void apply_pulled();
  void refused(wire::Refusal why);
  void retry_follow(Time now);
  void show();
  void engine_failed();
  void hold(Time now, const Report& held);
  void durable_to(Time now, std::uint64_t sequence);
  [[nodiscard]] auto retry_after() const -> Millis;
  [[nodiscard]] auto settled() const -> bool;

  template <typename R>
  void send(const std::string& to, R request, Millis timeout);
  template <typename R>
  void answer(Ticket ticket, std::variant<typename R::Reply, wire::Refusal> body);
  void refuse(Ticket ticket, wire::Refusal why);
  auto ask_report() -> std::uint64_t;
  [[nodiscard]] auto member(const std::string& node) const -> bool;

  CoreOptions options_;
  Actions out_;
  std::uint64_t last_id_{0};

  // The record as last read, never below term_.
  TermStore::Entry record_;
  std::uint64_t term_{0};
  bool record_busy_{false};   // one call at a time
  bool record_again_{false};  // something met since asks for another read
  std::optional<Time> next_read_;
  std::optional<action::SwapRecord> swap_;  // sent again until it is settled
  std::optional<Time> swap_retry_;

  Role role_{Role::Following};
  // The term in which this node has set its mode to lead. It never does so twice
  // in one term.
  std::uint64_t promoted_in_{0};

  // The engine.
  std::optional<Report> held_;  // as last read
  Mode mode_{Mode::Follower};
  Mode wanted_{Mode::Follower};
  bool engine_busy_{false};  // a SetMode or Resume is under way
  Mode asked_mode_{Mode::Follower};
  bool degraded_{false};
  std::optional<Time> engine_retry_;

  // Requests that wait.
  std::map<Ticket, Parked> parked_;

  // Leading.
  ChangeMarker marker_;  // this term's own
  std::map<std::string, std::uint64_t> reported_;

  // Following.
  Step step_{Step::Idle};
  std::uint64_t step_report_{0};
  std::optional<CallId> call_;  // of the PULL or REWIND_INFO under way
  std::optional<wire::PullAccepted> pulled_;  // but for the slice
  std::optional<Time> next_pull_;
  std::uint64_t echo_token_{0};
  Halt halt_{Halt::None};
  std::uint64_t rewind_in_{0};  // the term of the last Rewind

  // What is committed, as far as this node knows, and shown.
  std::uint64_t committed_{0};
  // There are snapshots of the units from here on. Below it are those recovered
  // when the DB was opened, and those sent from before a new leader's marker.
  std::uint64_t show_from_{0};
  std::uint64_t ingest_from_{0};  // as in action::Ingest, of the last one
  std::uint64_t asked_to_show_{0};
  std::optional<std::uint64_t> shown_;

  std::uint64_t sent_bound_{0};  // the highest vacuum bound a leader has sent
  // Vacuum may have dropped entries up to here.
  std::uint64_t dropped_to_{0};
};

}  // namespace bytecask::cluster

namespace bytecask::cluster {

auto marker_at(const std::vector<ChangeMarker>& markers,
               std::uint64_t sequence) noexcept -> ChangeMarker {
  const auto above = std::ranges::upper_bound(markers, sequence, {},
                                              &ChangeMarker::since_sequence);
  return above == markers.begin() ? kOriginMarker : *std::prev(above);
}

auto Report::position() const -> Position {
  return {durable_sequence, marker_at(markers, durable_sequence)};
}

auto last_common(const Log& a, const Log& b) -> Position {
  const auto sequence = agreement(a, b);
  return {sequence, marker_at(a.markers, sequence)};
}

Core::Core(CoreOptions options, std::optional<Report> held)
    : options_{std::move(options)}, held_{std::move(held)} {
  if (!held_) return;
  show_from_ = held_->durable_sequence;
  dropped_to_ = held_->vacuum_floor;
}

// ---------------------------------------------------------------------------
// Small parts
// ---------------------------------------------------------------------------

auto Core::retry_after() const -> Millis {
  return std::max(Millis{1}, options_.poll_interval / 25);
}

auto Core::member(const std::string& node) const -> bool {
  return is_member(record_.record, node);
}

// The engine has the mode that this role needs.
auto Core::settled() const -> bool {
  return !engine_busy_ && mode_ == wanted_;
}

auto Core::ask_report() -> std::uint64_t {
  const auto id = ++last_id_;
  act(action::ReadReport{id});
  return id;
}

template <typename R>
void Core::send(const std::string& to, R request, Millis timeout) {
  call_ = ++last_id_;
  act(action::Send{*call_, to,
                   wire::encode(wire::RequestMessage{term_, std::move(request)}),
                   timeout});
}

template <typename R>
void Core::answer(Ticket ticket,
                  std::variant<typename R::Reply, wire::Refusal> body) {
  act(action::Answer{
      ticket, wire::encode(wire::ReplyMessage<R>{term_, std::move(body)})});
  parked_.erase(ticket);
}

void Core::refuse(Ticket ticket, wire::Refusal why) {
  const auto request = parked_.at(ticket).message.body;
  std::visit([&]<typename R>(const R&) { answer<R>(ticket, why); }, request);
}

// Of each kind, one request of each sender waits: this one.
void Core::drop_earlier(Ticket ticket) {
  const auto& mine = parked_.at(ticket);
  std::erase_if(parked_, [&](const auto& entry) {
    const auto& [other, parked] = entry;
    if (other == ticket || parked.from != mine.from ||
        parked.message.body.index() != mine.message.body.index())
      return false;
    act(action::Answer{other, {}});
    return true;
  });
}

// Two reports of one DB may arrive in either order.
void Core::hold(Time now, const Report& held) {
  if (leads()) return durable_to(now, held.durable_sequence);
  if (!held_ || held.durable_sequence >= held_->durable_sequence) held_ = held;
}

// A leader hears of its own writes from whatever sees them first.
void Core::durable_to(Time now, std::uint64_t sequence) {
  if (sequence <= held_->durable_sequence) return;
  held_->durable_sequence = sequence;
  recount();
  answer_pulls(now);
}

// ---------------------------------------------------------------------------
// The record
// ---------------------------------------------------------------------------

auto Core::start(Time) -> Actions {
  read_record();
  return take();
}

void Core::read_record() {
  // A swap that is not settled is sent again first.
  if (record_busy_ || swap_) {
    record_again_ = true;
    return;
  }
  record_busy_ = true;
  record_again_ = false;
  next_read_.reset();
  act(action::ReadRecord{});
}

void Core::swap(TermRecord next) {
  swap_ = action::SwapRecord{record_.version, std::move(next)};
  record_busy_ = true;
  next_read_.reset();
  act(*swap_);
}

auto Core::on_swapped(Time now, TermStore::Swapped answer) -> Actions {
  record_busy_ = false;
  if (answer == TermStore::Swapped::Unknown) {
    swap_retry_ = now + retry_after();
    return take();
  }
  // What became of it is read from the record.
  swap_.reset();
  read_record();
  return take();
}

auto Core::on_record(Time now, std::optional<TermStore::Entry> entry)
    -> Actions {
  record_busy_ = false;
  // No record, or one of a lower term, is a store that is away.
  const auto usable = entry && entry->record.term > 0 &&
                      entry->record.term >= term_;
  if (usable) {
    record_ = std::move(*entry);
    if (record_.record.term > term_) adopt();
    if (halt_ == Halt::NotMember && member(options_.self)) halt_ = Halt::None;
  }
  next_read_ = now + (usable && !record_.record.leader.empty()
                          ? options_.poll_interval
                          : retry_after());

  if (usable && role_ == Role::Promoting && mode_ == Mode::Leader) {
    const auto mine = record_.record.markers.find(term_);
    if (mine == record_.record.markers.end()) {
      register_marker();
    } else if (mine->second == marker_) {
      role_ = Role::Leading;
    } else {
      step_down();
    }
  }

  // The requests of a higher term that waited for this answer.
  std::vector<Ticket> unmet;
  for (const auto& [ticket, parked] : parked_)
    if (parked.message.term > term_) unmet.push_back(ticket);
  for (const auto ticket : unmet) refuse(ticket, wire::Refusal::NotReady);

  if (leads()) {
    recount();
    answer_pulls(now);
  }
  if (record_again_) read_record();
  advance(now);
  return take();
}

// The record is of a higher term than this node was in.
void Core::adopt() {
  term_ = record_.record.term;
  // Another leader may have what the last one did not.
  if (halt_ != Halt::NotMember) halt_ = Halt::None;
  std::vector<Ticket> old;
  for (const auto& [ticket, parked] : parked_)
    if (parked.message.term < term_) old.push_back(ticket);
  for (const auto ticket : old) refuse(ticket, wire::Refusal::HigherTerm);
  step_down();

  // An ingest or a rewind under way ends by itself. Of the reply that brought
  // the slice nothing else is used.
  pulled_.reset();
  call_.reset();
  step_report_ = 0;
  if (step_ != Step::Ingesting && step_ != Step::Rewinding) step_ = Step::Idle;
  echo_token_ = 0;
  next_pull_.reset();
}

void Core::step_down() {
  wanted_ = Mode::Follower;
  role_ = Role::Following;
  // A node may have rewound since it reported, so no later term counts it.
  reported_.clear();
  std::vector<Ticket> pulls;
  for (const auto& [ticket, parked] : parked_)
    if (std::holds_alternative<wire::PullRequest>(parked.message.body) &&
        parked.message.term == term_)
      pulls.push_back(ticket);
  for (const auto ticket : pulls) refuse(ticket, wire::Refusal::NotLeading);
}

// ---------------------------------------------------------------------------
// What may start
// ---------------------------------------------------------------------------

void Core::advance(Time now) {
  drive_engine(now);
  maybe_promote();
  drive_engine(now);
  std::vector<Ticket> waiting;
  for (const auto& [ticket, parked] : parked_)
    if (parked.report == 0 && !parked.reading && !parked.until)
      waiting.push_back(ticket);
  for (const auto ticket : waiting)
    if (parked_.contains(ticket)) dispatch(now, ticket);
  maybe_follow(now);
}

void Core::drive_engine(Time now) {
  if (engine_busy_ || (engine_retry_ && *engine_retry_ > now)) return;
  engine_retry_.reset();
  if (mode_ != wanted_) {
    engine_busy_ = true;
    asked_mode_ = wanted_;
    act(action::SetMode{wanted_});
  } else if (degraded_ && step_ != Step::Ingesting && step_ != Step::Rewinding) {
    engine_busy_ = true;
    act(action::Resume{});
  }
}

void Core::maybe_promote() {
  const auto& record = record_.record;
  if (role_ != Role::Following || term_ == 0 || record.leader != options_.self ||
      promoted_in_ == term_ || record.markers.contains(term_))
    return;
  if (!held_ || degraded_ || !settled() || step_ == Step::Ingesting ||
      step_ == Step::Rewinding)
    return;
  promoted_in_ = term_;
  role_ = Role::Promoting;
  wanted_ = Mode::Leader;
}

auto Core::on_mode(Time now, std::optional<Report> held) -> Actions {
  engine_busy_ = false;
  if (!held) {
    engine_retry_ = now + retry_after();
    engine_failed();
    advance(now);
    return take();
  }
  mode_ = asked_mode_;
  held_ = std::move(*held);
  if (role_ == Role::Promoting && mode_ == Mode::Leader) {
    marker_ = held_->position().marker;
    // A swap of an earlier term may not be settled yet: on_record() registers.
    if (record_busy_ || swap_)
      record_again_ = true;
    else
      register_marker();
  }
  advance(now);
  return take();
}

void Core::register_marker() {
  auto next = cluster::register_marker(record_.record, term_, options_.self,
                                       marker_);
  if (next)
    swap(std::move(*next));
  else
    read_record();
}

void Core::maybe_prune() {
  if (!leads() || record_busy_ || swap_ || committed_ < marker_.since_sequence)
    return;
  auto next = prune(record_.record, term_, options_.self);
  if (next) swap(std::move(*next));
}

auto Core::on_engine_failed(Time now) -> Actions {
  engine_failed();
  advance(now);
  return take();
}

// It never leads again in this term: promoted_in_ says so.
void Core::engine_failed() {
  degraded_ = true;
  step_down();
}

auto Core::on_resumed(Time now, std::optional<Report> held) -> Actions {
  engine_busy_ = false;
  if (held) {
    degraded_ = false;
    held_ = std::move(*held);
    // Of a slice that failed after it was written there are no snapshots.
    show_from_ = std::max(show_from_, held_->durable_sequence);
  } else {
    engine_retry_ = now + retry_after();
  }
  advance(now);
  return take();
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

auto Core::on_request(Time now, Ticket ticket, std::string from,
                      wire::RequestMessage message) -> Actions {
  if (message.term == 0) {  // no node sends it
    act(action::Answer{ticket, {}});
    return take();
  }
  parked_.emplace(ticket, Parked{std::move(from), std::move(message), {}});
  if (parked_.at(ticket).message.term > term_) {
    drop_earlier(ticket);
    read_record();
  } else {
    dispatch(now, ticket);
  }
  return take();
}

void Core::on_cancel(Ticket ticket) { parked_.erase(ticket); }

// Answers a request, or lets it wait. advance() tries again.
void Core::dispatch(Time now, Ticket ticket) {
  auto& parked = parked_.at(ticket);
  if (parked.message.term > term_) return;
  if (parked.message.term < term_) return refuse(ticket, wire::Refusal::HigherTerm);

  std::visit(
      [&]<typename R>(const R& request) {
        if constexpr (std::is_same_v<R, wire::PromiseRequest>) {
          if (!held_) return refuse(ticket, wire::Refusal::NoData);
          drop_earlier(ticket);
          // A leader of an earlier term has stepped down in the engine first.
          if (role_ == Role::Following && !settled()) return;
          if (step_ == Step::Rewinding) return;
          parked.report = ask_report();
        } else if constexpr (std::is_same_v<R, wire::ConfirmRequest>) {
          if (!held_) return refuse(ticket, wire::Refusal::NoData);
          answer<R>(ticket, wire::ConfirmReply{request.nonce});
        } else if constexpr (std::is_same_v<R, wire::PullRequest>) {
          const auto pull = request;
          on_pull(now, ticket, pull);
        } else if constexpr (std::is_same_v<R, wire::RewindInfoRequest>) {
          if (!leads()) return refuse(ticket, wire::Refusal::NotLeading);
          if (!member(parked.from))
            return refuse(ticket, wire::Refusal::NotMember);
          const Log asked{request.durable_sequence, request.markers};
          const auto common = last_common(*held_, asked);
          answer<R>(ticket, wire::RewindInfoReply{
                                common, common.sequence >= dropped_to_});
        } else {
          refuse(ticket, wire::Refusal::NotReady);
        }
      },
      parked.message.body);
}

auto Core::on_report(Time now, std::uint64_t id, const Report& held)
    -> Actions {
  hold(now, held);
  if (id == step_report_) {
    step_report_ = 0;
    if (step_ == Step::Reading) {
      step_ = Step::Pulling;
      send(record_.record.leader,
           wire::PullRequest{held.position(), options_.max_pull_bytes,
                             committed_, sent_bound_, echo_token_,
                             options_.limits.max_key_bytes,
                             options_.limits.max_value_bytes,
                             options_.max_plan_bytes},
           options_.poll_interval * 2);
    } else if (step_ == Step::ReadingFork) {
      step_ = Step::AskingRewind;
      send(record_.record.leader,
           wire::RewindInfoRequest{held.durable_sequence, held.markers},
           options_.poll_interval);
    }
    return take();
  }
  const auto waiting = std::ranges::find_if(
      parked_, [&](const auto& entry) { return entry.second.report == id; });
  if (waiting != parked_.end()) {
    const auto can_lead = !degraded_ && role_ == Role::Following &&
                          promoted_in_ != term_ &&
                          !record_.record.markers.contains(term_);
    answer<wire::PromiseRequest>(
        waiting->first,
        wire::PromiseReply{can_lead, held.durable_sequence, held.markers});
  }
  advance(now);
  return take();
}

// ---------------------------------------------------------------------------
// Leading
// ---------------------------------------------------------------------------

void Core::on_pull(Time now, Ticket ticket, const wire::PullRequest& pull) {
  auto& parked = parked_.at(ticket);
  const auto deny = [&](wire::PullDenied why) {
    answer<wire::PullRequest>(ticket, wire::PullReply{why});
  };
  if (!leads()) return refuse(ticket, wire::Refusal::NotLeading);
  if (!member(parked.from)) return refuse(ticket, wire::Refusal::NotMember);
  if (pull.max_key_bytes < options_.limits.max_key_bytes ||
      pull.max_value_bytes < options_.limits.max_value_bytes ||
      pull.max_plan_bytes < options_.max_plan_bytes)
    return deny(wire::PullDenied::LimitsTooLow);
  if (pull.at.sequence > held_->durable_sequence ||
      marker_at(held_->markers, pull.at.sequence) != pull.at.marker)
    return deny(wire::PullDenied::Forked);
  // Every member is at or above what vacuum may have dropped, as long as the
  // members do not change. A node that is added has to be checked for it.
  auto& reported = reported_[parked.from];
  if (pull.at.sequence < reported) return deny(wire::PullDenied::CopyNeeded);

  drop_earlier(ticket);
  reported = pull.at.sequence;
  recount();
  answer_pulls(now);
}

void Core::answer_pulls(Time now) {
  std::vector<Ticket> pulls;
  for (const auto& [ticket, parked] : parked_)
    if (std::holds_alternative<wire::PullRequest>(parked.message.body) &&
        parked.message.term == term_ && !parked.reading)
      pulls.push_back(ticket);
  for (const auto ticket : pulls) answer_pull(now, ticket, parked_.at(ticket));
}

void Core::answer_pull(Time now, Ticket ticket, Parked& parked) {
  const auto& pull = std::get<wire::PullRequest>(parked.message.body);
  if (held_->durable_sequence > pull.at.sequence) {
    parked.reading = true;
    act(action::ReadSlice{ticket, pull.at.sequence,
                          std::min(pull.max_bytes, options_.max_pull_bytes)});
    return;
  }
  if (!parked.until) parked.until = now + options_.poll_interval;
  if (committed_ > pull.last_committed ||
      vacuum_bound() > pull.last_vacuum_bound || *parked.until <= now)
    send_slice(ticket,
               wire::Slice{ChangeHeader{pull.at.marker, pull.at.sequence}});
}

void Core::send_slice(Ticket ticket, wire::Slice slice) {
  answer<wire::PullRequest>(
      ticket, wire::PullReply{wire::PullAccepted{
                  committed_, vacuum_bound(), marker_.since_sequence, ++last_id_,
                  std::move(slice)}});
}

auto Core::on_slice(Time now, Ticket ticket, std::optional<wire::Slice> slice)
    -> Actions {
  // A node that holds what it was sent has not forked.
  if (slice && leads() && !slice->empty())
    durable_to(now, slice->entries().back().sequence);
  const auto waiting = parked_.find(ticket);
  // Gone with the term, or with a later pull of the same node.
  if (waiting == parked_.end()) return take();
  if (slice) {
    send_slice(ticket, std::move(*slice));
  } else {
    parked_.erase(waiting);
    act(action::Answer{ticket, {}});
  }
  return take();
}

auto Core::on_durable(Time now, std::uint64_t sequence) -> Actions {
  if (leads()) durable_to(now, sequence);
  return take();
}

// A majority of the members holds everything up to the new position, and this
// leader's marker below it.
void Core::recount() {
  std::vector<std::uint64_t> held;
  for (const auto& node : record_.record.members) {
    const auto reported = reported_.find(node);
    held.push_back(node == options_.self ? held_->durable_sequence
                   : reported == reported_.end() ? 0
                                                 : reported->second);
  }
  if (held.empty()) return;
  std::ranges::sort(held, std::greater{});
  const auto by_majority = held[held.size() / 2];
  if (by_majority >= marker_.since_sequence && by_majority > committed_)
    committed_ = by_majority;
  dropped_to_ = std::max(dropped_to_, vacuum_bound());
  show();
  maybe_prune();
}

auto Core::vacuum_bound() const -> std::uint64_t {
  if (!leads()) return sent_bound_;
  auto bound = held_->durable_sequence;
  for (const auto& node : record_.record.members) {
    if (node == options_.self) continue;
    const auto reported = reported_.find(node);
    bound = std::min(bound, reported == reported_.end() ? 0 : reported->second);
  }
  return bound;
}

// ---------------------------------------------------------------------------
// Following
// ---------------------------------------------------------------------------

void Core::maybe_follow(Time now) {
  const auto& leader = record_.record.leader;
  if (role_ != Role::Following || leader.empty() || leader == options_.self)
    return;
  if (!held_ || degraded_ || !settled() || halt_ != Halt::None ||
      step_ != Step::Idle || (next_pull_ && *next_pull_ > now))
    return;
  next_pull_.reset();
  step_ = Step::Reading;
  step_report_ = ask_report();
}

void Core::retry_follow(Time now) {
  step_ = Step::Idle;
  next_pull_ = now + retry_after();
}

auto Core::on_reply(Time now, CallId call, std::optional<BytesView> reply)
    -> Actions {
  if (call_ != call) return take();
  call_.reset();
  if (!reply) {
    // The leader may be another one by now.
    retry_follow(now);
    read_record();
    return take();
  }
  if (step_ == Step::Pulling) {
    if (auto answer = read_reply<wire::PullRequest>(now, *reply))
      on_pull_reply(std::move(*answer));
  } else if (step_ == Step::AskingRewind) {
    if (const auto answer = read_reply<wire::RewindInfoRequest>(now, *reply))
      on_rewind_reply(*answer);
  }
  advance(now);
  return take();
}

// The body of a reply of this term, or nullopt once the reason for having none
// is dealt with.
template <typename R>
auto Core::read_reply(Time now, BytesView bytes)
    -> std::optional<typename R::Reply> {
  retry_follow(now);
  try {
    auto decoded = wire::decode_reply<R>(bytes);
    auto* message = std::get_if<wire::ReplyMessage<R>>(&decoded);
    if (message == nullptr) return std::nullopt;  // a Rejection
    if (const auto* why = std::get_if<wire::Refusal>(&message->body)) {
      refused(*why);
      return std::nullopt;
    }
    if (message->term != term_) return std::nullopt;
    return std::get<typename R::Reply>(std::move(message->body));
  } catch (const wire::WireError&) {
    return std::nullopt;
  }
}

void Core::refused(wire::Refusal why) {
  if (why == wire::Refusal::NotMember) halt_ = Halt::NotMember;
  read_record();
}

void Core::on_pull_reply(wire::PullReply reply) {
  if (const auto* denied = std::get_if<wire::PullDenied>(&reply)) {
    switch (*denied) {
      case wire::PullDenied::Forked:
        step_ = Step::ReadingFork;
        step_report_ = ask_report();
        return;
      case wire::PullDenied::CopyNeeded:
        halt_ = Halt::CopyNeeded;
        return;
      case wire::PullDenied::LimitsTooLow:
        halt_ = Halt::LimitsTooLow;
        return;
    }
  }
  pulled_ = std::get<wire::PullAccepted>(std::move(reply));
  next_pull_.reset();
  if (pulled_->slice.empty()) return apply_pulled();
  step_ = Step::Ingesting;
  // This node shares its whole log with the leader.
  const auto at = held_->durable_sequence;
  committed_ = std::max(committed_, std::min(pulled_->committed, at));
  show();
  // Units that may come to be shown on their own: none below what is committed
  // by then, as each snapshot costs. A new leader commits nothing below its
  // marker, but it may know of a position there that is committed.
  ingest_from_ = std::max(committed_, pulled_->committed > at
                                          ? pulled_->committed
                                          : pulled_->leader_marker_sequence);
  act(action::Ingest{std::exchange(pulled_->slice, {}), ingest_from_});
}

// What the leader has said, once its slice is in the log.
void Core::apply_pulled() {
  if (!pulled_) return;
  committed_ = std::max(committed_, pulled_->committed);
  sent_bound_ = std::max(sent_bound_, pulled_->vacuum_bound);
  dropped_to_ = std::max(dropped_to_, sent_bound_);
  echo_token_ = pulled_->reply_token;
  pulled_.reset();
  show();
}

auto Core::on_ingested(Time now, std::optional<Report> held) -> Actions {
  step_ = Step::Idle;
  next_pull_.reset();
  if (held) {
    hold(now, *held);
    // Below ingest_from_ the units of the slice left no snapshot behind.
    show_from_ = std::max(
        show_from_, std::min(ingest_from_, held_->durable_sequence));
    apply_pulled();
  } else {
    pulled_.reset();
    retry_follow(now);
    engine_failed();
  }
  advance(now);
  return take();
}

void Core::on_rewind_reply(const wire::RewindInfoReply& reply) {
  const auto& common = reply.common;
  // Nothing that was shown is above it: the leader's marker is registered, so
  // its log holds every committed write. Checked, as it would be lost here.
  if (!reply.can_serve || (shown_ && common.sequence < *shown_)) {
    halt_ = Halt::CopyNeeded;
    return;
  }
  if (common == held_->position()) return;  // no fork: pull again
  step_ = Step::Rewinding;
  rewind_in_ = term_;
  act(action::Rewind{common});
}

auto Core::on_rewound(Time now, std::optional<Report> held) -> Actions {
  step_ = Step::Idle;
  if (held) {
    held_ = std::move(*held);
    // The same position is shown again, from the DB that is open now.
    asked_to_show_ = 0;
    sent_bound_ = 0;
  } else if (rewind_in_ == term_) {
    halt_ = Halt::CopyNeeded;
  }
  show_from_ = held_->durable_sequence;
  next_pull_.reset();
  advance(now);
  return take();
}

// ---------------------------------------------------------------------------
// Showing, and time
// ---------------------------------------------------------------------------

void Core::show() {
  const auto sequence = std::min(committed_, held_->durable_sequence);
  if (sequence == 0 || sequence < show_from_ || sequence <= asked_to_show_)
    return;
  asked_to_show_ = sequence;
  act(action::Show{sequence});
}

void Core::on_shown(std::uint64_t sequence) {
  shown_ = std::max(shown_.value_or(0), sequence);
}

auto Core::next_deadline() const -> std::optional<Time> {
  std::optional<Time> first;
  const auto add = [&](const std::optional<Time>& at) {
    if (at && (!first || *at < *first)) first = at;
  };
  add(next_read_);
  add(swap_retry_);
  add(engine_retry_);
  if (step_ == Step::Idle) add(next_pull_);
  for (const auto& [ticket, parked] : parked_)
    if (!parked.reading) add(parked.until);
  return first;
}

auto Core::on_time(Time now) -> Actions {
  if (swap_retry_ && *swap_retry_ <= now) {
    swap_retry_.reset();
    record_busy_ = true;
    act(*swap_);
  }
  if (next_read_ && *next_read_ <= now) read_record();
  // maybe_follow() goes on as soon as the rest allows it.
  if (next_pull_ && *next_pull_ <= now) next_pull_.reset();
  if (leads()) answer_pulls(now);
  advance(now);
  return take();
}

}  // namespace bytecask::cluster

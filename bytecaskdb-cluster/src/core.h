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

#pragma once

#include "term_record.h"
#include "wire.h"

#include <bytecask_cluster.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace bytecask::cluster {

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
  // The leader's own log is durable up to here.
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

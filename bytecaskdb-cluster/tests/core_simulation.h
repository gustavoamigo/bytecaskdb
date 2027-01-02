// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Several protocol cores, each with a real database, and a controller, on one
// thread. A seed chooses the order of everything that could happen next, which
// messages are lost, and when a node crashes. Time is virtual.

#pragma once

#include "memory_term_store.h"

#include <bytecask_cluster.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <unistd.h>

import bytecask.cluster.core;
import bytecask.cluster.term_record;
import bytecask.cluster.wire;

namespace bytecask::cluster::simulation {

// A rule of the protocol does not hold.
struct Broken {
  std::string rule;
};
inline void require(bool holds, const std::string& rule) {
  if (!holds) throw Broken{rule};
}

// In percent, of each message, call or step.
struct Faults {
  unsigned lost{0};
  unsigned crash{0};
  unsigned store{0};
  unsigned engine{0};
  unsigned raise{0};
};

class World {
public:
  World(std::uint64_t seed, int nodes, Faults faults)
      : rng_{seed},
        faults_{faults},
        dir_{std::filesystem::temp_directory_path() /
             ("bytecask_cluster_core_" + std::to_string(::getpid()) + "_" +
              std::to_string(seed))} {
    std::filesystem::remove_all(dir_);
    std::vector<std::string> ids;
    for (int i = 0; i < nodes; ++i) ids.push_back("n" + std::to_string(i));
    const auto record = first_record(ids.front(), ids, {});
    (void)store_.swap("", record, {});
    for (const auto& id : ids) open(id);
  }
  ~World() {
    nodes_.clear();
    std::error_code ignored;
    std::filesystem::remove_all(dir_, ignored);
  }
  World(const World&) = delete;
  World& operator=(const World&) = delete;

  void run(int steps) {
    for (int i = 0; i < steps; ++i) step();
  }

  // Without faults every node comes to hold, and show, what the leader does.
  void settle() {
    faults_ = {};
    for (int i = 0; i < 20'000; ++i) {
      if (settled()) return;
      step(/*write=*/false);
    }
    std::string state = "no progress without faults:";
    for (const auto& [id, n] : nodes_)
      state += " " + id + "(term " + std::to_string(n.core->term()) + " role " +
               std::to_string(static_cast<int>(n.core->role())) + " halt " +
               std::to_string(static_cast<int>(n.core->halt())) + " holds " +
               std::to_string(n.db->durable_sequence()) + " shows " +
               std::to_string(n.core->shown().value_or(0)) + ")";
    throw Broken{state};
  }

  // How often each thing happened, to see that a run was worth it.
  std::map<std::string, int> seen;

private:
  struct Node {
    std::uint64_t life{0};
    std::unique_ptr<DB> db;
    std::unique_ptr<Core> core;
    std::map<std::uint64_t, Snapshot> snapshots;
    std::optional<std::uint64_t> shown;
    std::uint64_t counted{0};  // the committed position that was checked last
  };
  using Event = std::function<void()>;

  auto chance(unsigned percent) -> bool { return rng_() % 100 < percent; }
  void soon(Event e) { events_.push_back(std::move(e)); }

  // --- One step -----------------------------------------------------------

  void step(bool write = true) {
    if (chance(faults_.crash)) crash();
    if (write && chance(20)) put();
    if (chance(5)) control();
    if (chance(5)) vacuum();
    if (chance(5)) copy();
    if (chance(faults_.lost) && chance(20)) cancel();
    if (chance(faults_.engine) && chance(50)) {
      const auto id = any();
      act(id, nodes_.at(id).core->on_engine_failed(now_));
    }
    if (events_.empty() || chance(3)) return pass_time();
    const auto i = rng_() % events_.size();
    const auto event = std::move(events_[i]);
    events_.erase(events_.begin() + static_cast<std::ptrdiff_t>(i));
    event();
  }

  void pass_time() {
    std::optional<Time> next;
    for (const auto& [id, n] : nodes_)
      if (const auto at = n.core->next_deadline(); at && (!next || *at < *next))
        next = at;
    if (!next) return;
    now_ = std::max(now_, *next);
    for (auto& [id, n] : nodes_)
      if (const auto at = n.core->next_deadline(); at && *at <= now_)
        act_on_time(id, n);
  }

  void act_on_time(const std::string& id, Node& n) {
    act(id, n.core->on_time(now_));
    const auto next = n.core->next_deadline();
    require(!next || *next > now_, "a deadline that has come is dealt with");
  }

  void cancel() {
    if (waiting_.empty()) return;
    const auto it = std::next(
        waiting_.begin(), static_cast<std::ptrdiff_t>(rng_() % waiting_.size()));
    nodes_.at(it->second.node).core->on_cancel(it->first);
    soon([done = std::move(it->second.done)] { done(std::nullopt); });
    waiting_.erase(it);
  }

  auto any() -> const std::string& {
    return std::next(nodes_.begin(),
                     static_cast<std::ptrdiff_t>(rng_() % nodes_.size()))
        ->first;
  }

  void crash() {
    ++seen["crash"];
    restart(any(), [] {});
  }

  // What the copy of a directory will do, in one step.
  void copy() {
    const auto id = any();
    const auto& core = *nodes_.at(id).core;
    const auto leader = nodes_.find(core.leader());
    if (core.halt() != Halt::CopyNeeded || leader == nodes_.end() ||
        !leader->second.core->leads() ||
        leader->second.core->term() != core.term())
      return;
    ++seen["copy"];
    restart(id, [&] {
      std::filesystem::remove_all(dir_ / id);
      std::filesystem::copy(dir_ / leader->first, dir_ / id);
    });
  }

  void restart(const std::string& id, const std::function<void()>& meanwhile) {
    nodes_.at(id).db.reset();
    meanwhile();
    // Whoever waits for its answer gets none.
    for (auto it = waiting_.begin(); it != waiting_.end();) {
      if (it->second.node != id) {
        ++it;
        continue;
      }
      soon([done = std::move(it->second.done)] { done(std::nullopt); });
      it = waiting_.erase(it);
    }
    open(id);
  }

  void put() {
    auto& n = nodes_.at(any());
    if (!n.core->leads()) return;
    const auto key = "k" + std::to_string(rng_() % 20);
    const auto value = std::to_string(++writes_);
    const auto as_view = [](const std::string& s) {
      return std::as_bytes(std::span{s.data(), s.size()});
    };
    if (chance(20))
      (void)n.db->del({}, as_view(key));
    else
      (void)n.db->put({}, as_view(key), as_view(value));
    ++seen["write"];
    keep(n, n.db->snapshot());
    const auto id = id_of(n);
    // The writer may be slower to say so than others are to see it.
    soon(alive(id, [this, id, at = n.db->durable_sequence()](Node& me) {
      act(id, me.core->on_durable(now_, at));
    }));
  }

  // As the shell does it: up to what every member holds and this node shows.
  void vacuum() {
    auto& n = nodes_.at(any());
    if (!n.shown) return;
    const auto committed = n.snapshots.find(*n.shown);
    // After a rewind it waits until something is shown from the new DB.
    if (committed == n.snapshots.end()) return;
    VacuumOptions options;
    options.fragmentation_threshold = 0.01;
    options.retain_after = n.core->vacuum_bound();
    options.committed_snap = &committed->second;
    if (n.db->vacuum(options)) ++seen["vacuum"];
  }

  // --- Nodes ----------------------------------------------------------------

  auto id_of(const Node& n) const -> std::string {
    return std::ranges::find_if(nodes_,
                                [&](const auto& e) { return &e.second == &n; })
        ->first;
  }

  static auto report(const DB& db) -> Report {
    Report held;
    held.durable_sequence = db.durable_sequence();
    held.markers = db.markers();
    std::erase_if(held.markers, [&](const auto& m) {
      return m.since_sequence > held.durable_sequence;
    });
    held.vacuum_floor = db.vacuum_floor();
    return held;
  }

  static void keep(Node& n, Snapshot snap) {
    const auto sequence = snap.sequence();
    n.snapshots.insert_or_assign(sequence, std::move(snap));
  }

  void open_db(const std::string& id) {
    auto& n = nodes_.at(id);
    Options options;
    options.initial_mode = Mode::Follower;
    options.recovery_threads = 1;
    options.max_file_bytes = 400;
    n.db = std::unique_ptr<DB>{new DB(DB::open(dir_ / id, options))};
    n.snapshots.clear();
    keep(n, n.db->snapshot());
  }

  void open(const std::string& id) {
    auto& n = nodes_[id];
    ++n.life;
    open_db(id);
    n.shown.reset();
    n.counted = 0;
    CoreOptions core;
    core.self = id;
    core.max_pull_bytes = 1 + rng_() % 200;
    n.core = std::make_unique<Core>(core, report(*n.db));
    act(id, n.core->start(now_));
  }

  // Runs f on the node if it has not crashed since.
  auto alive(const std::string& id, std::function<void(Node&)> then) -> Event {
    return [this, id, life = nodes_.at(id).life, f = std::move(then)] {
      auto& n = nodes_.at(id);
      if (n.life == life) f(n);
    };
  }

  void act(const std::string& id, Actions actions) {
    check_counted(nodes_.at(id));
    for (auto& a : actions)
      std::visit([&](auto& one) { act(id, std::move(one)); }, a);
  }

  void act(const std::string& id, action::Send a) {
    const auto lost = alive(id, [this, id, call = a.call](Node& me) {
      act(id, me.core->on_reply(now_, call, std::nullopt));
    });
    if (chance(faults_.lost)) return soon(lost);
    const auto life = nodes_.at(id).life;
    request(id, a.to, std::move(a.request),
            [this, id, life, call = a.call](std::optional<Bytes> reply) {
              auto& me = nodes_.at(id);
              if (me.life != life) return;
              std::optional<BytesView> view;
              if (reply) view = *reply;
              act(id, me.core->on_reply(now_, call, view));
            });
  }

  // `answered` is called once, with nullopt for a lost reply.
  void request(const std::string& from, const std::string& to, Bytes message,
               std::function<void(std::optional<Bytes>)> answered) {
    soon([this, from, to, bytes = std::move(message),
          done = std::move(answered)] {
      auto& n = nodes_.at(to);
      const auto ticket = ++tickets_;
      waiting_[ticket] = {to, done};
      act(to, n.core->on_request(now_, ticket, from,
                                 wire::decode_request(bytes)));
    });
  }

  void act(const std::string&, action::Answer a) {
    const auto found = waiting_.find(a.ticket);
    require(found != waiting_.end(), "a request is answered once");
    const auto done = std::move(found->second.done);
    waiting_.erase(found);
    if (a.reply.empty() || chance(faults_.lost))
      soon([done] { done(std::nullopt); });
    else
      soon([done, reply = std::move(a.reply)] { done(reply); });
  }

  void act(const std::string& id, action::ReadRecord) {
    soon(alive(id, [this, id](Node& n) {
      if (chance(faults_.store))
        store_.fail_next({MemoryTermStore::Fault::RequestLost});
      act(id, n.core->on_record(now_, store_.read({})));
    }));
  }

  void act(const std::string& id, action::SwapRecord a) {
    const auto life = nodes_.at(id).life;
    // The store may still get it after the node has crashed.
    soon([this, id, life, next = std::move(a)] {
      if (chance(faults_.store)) {
        using Fault = MemoryTermStore::Fault;
        const Fault faults[] = {Fault::RequestLost, Fault::AnswerLost,
                                Fault::Late};
        store_.fail_next({faults[rng_() % 3]});
      }
      const auto answer = store_.swap(next.version, next.next, {});
      if (chance(30)) (void)store_.deliver_late();
      auto& n = nodes_.at(id);
      if (n.life == life) act(id, n.core->on_swapped(now_, answer));
    });
  }

  void act(const std::string& id, action::SetMode a) {
    soon(alive(id, [this, id, a](Node& n) {
      if (chance(faults_.engine))
        return act(id, n.core->on_mode(now_, std::nullopt));
      n.db->set_mode(a.mode);
      keep(n, n.db->snapshot());
      if (a.mode == Mode::Leader) ++seen["promotion"];
      act(id, n.core->on_mode(now_, report(*n.db)));
    }));
  }

  void act(const std::string& id, action::Resume) {
    soon(alive(id, [this, id](Node& n) {
      if (chance(faults_.engine))
        return act(id, n.core->on_resumed(now_, std::nullopt));
      n.db->resume();
      keep(n, n.db->snapshot());
      act(id, n.core->on_resumed(now_, report(*n.db)));
    }));
  }

  void act(const std::string& id, action::ReadReport a) {
    soon(alive(id, [this, id, a](Node& n) {
      act(id, n.core->on_report(now_, a.id, report(*n.db)));
    }));
  }

  void act(const std::string& id, action::ReadSlice a) {
    soon(alive(id, [this, id, a](Node& n) {
      const auto snap = n.db->snapshot();
      auto changes = n.db->changes_since(snap, a.from, a.max_bytes);
      wire::Slice slice{changes.header};
      for (const auto& entry : changes.entries) slice.add(entry);
      act(id, n.core->on_slice(now_, a.ticket, std::move(slice)));
    }));
  }

  void act(const std::string& id, action::Ingest a) {
    soon(alive(id, [this, id, a](Node& n) {
      const auto fails = chance(faults_.engine);
      // It throws before the entries are in the log, or after.
      if (fails && chance(50))
        return act(id, n.core->on_ingested(now_, std::nullopt));
      std::vector<Snapshot> units;
      n.db->ingest(a.slice.header, a.slice.entries(), a.min_snapshot_sequence,
                   &units);
      if (fails) return act(id, n.core->on_ingested(now_, std::nullopt));
      for (auto& unit : units) keep(n, std::move(unit));
      act(id, n.core->on_ingested(now_, report(*n.db)));
    }));
  }

  void act(const std::string& id, action::Rewind a) {
    soon(alive(id, [this, id, a, term = nodes_.at(id).core->term()](Node& n) {
      // The shell asks the core again before it closes the DB.
      if (n.core->term() != term)
        return act(id, n.core->on_rewound(now_, std::nullopt));
      ++seen["rewind"];
      n.db->close();
      n.db.reset();
      const auto done =
          DB::truncate_after(dir_ / id, a.common.sequence, a.common.marker);
      open_db(id);
      act(id, n.core->on_rewound(
                  now_, done ? std::optional{report(*n.db)} : std::nullopt));
    }));
  }

  // --- What is shown --------------------------------------------------------

  static auto contents(const Snapshot& snap) -> std::string {
    std::string out;
    for (const auto& e : snap.iter_from({})) {
      for (const auto part : {e.key, e.value}) {
        for (const auto b : part) out += std::to_integer<char>(b);
        out += '\0';
      }
    }
    return out;
  }

  void act(const std::string& id, action::Show a) {
    // Shown at once: showing late is for the shell's own tests.
    auto& n = nodes_.at(id);
    auto at = n.snapshots.upper_bound(a.sequence);
    require(at != n.snapshots.begin(), "there is a snapshot to show");
    --at;
    const auto sequence = at->first;
    const auto& snap = at->second;
    if (sequence != a.sequence) {
      std::string have;
      for (const auto& [at_, snap_] : n.snapshots)
        have += " " + std::to_string(at_);
      throw Broken{"what is committed here is shown: " + id + " asked for " +
                   std::to_string(a.sequence) + " holds " +
                   std::to_string(n.db->durable_sequence()) + " has" + have};
    }
    require(!n.shown || sequence >= *n.shown, "snapshot() never goes back");
    ++seen["show"];
    n.shown = sequence;
    auto& highest = highest_shown_[id];
    require(sequence >= highest, "nor over a restart");
    highest = sequence;
    check_committed(sequence, snap);
    n.snapshots.erase(n.snapshots.begin(), at);
    n.core->on_shown(sequence);
  }

  // All that is ever shown, on any node, is one history, and a majority holds it.
  void check_committed(std::uint64_t sequence, const Snapshot& snap) {
    const auto state = std::pair{snap.marker(), contents(snap)};
    const auto [known, added] = committed_.emplace(sequence, state);
    require(known->second.first == state.first &&
                known->second.second == state.second,
            "two nodes show different states at one position");
    const auto holders = std::ranges::count_if(nodes_, [&](const auto& e) {
      return holds(*e.second.db, sequence, state.first);
    });
    require(static_cast<std::size_t>(holders) * 2 > nodes_.size(),
            "a majority holds what is shown");
  }

  static auto holds(const DB& db, std::uint64_t sequence, ChangeMarker marker)
      -> bool {
    const auto held = report(db);
    return held.durable_sequence >= sequence &&
           marker_at(held.markers, sequence) == marker;
  }

  // What a leader counts as committed is held by a majority, above its marker.
  void check_counted(Node& n) {
    const auto sequence = n.core->committed();
    if (!n.core->leads()) {
      n.counted = sequence;  // heard from a leader
      return;
    }
    if (sequence <= n.counted) return;
    n.counted = sequence;
    const auto marker = n.db->snapshot().marker();
    require(sequence >= marker.since_sequence,
            "a leader commits from its marker on");
    const auto holders = std::ranges::count_if(nodes_, [&](const auto& e) {
      return holds(*e.second.db, sequence, marker);
    });
    require(static_cast<std::size_t>(holders) * 2 > nodes_.size(),
            "a majority holds what a leader counts as committed");
  }

  // All that was ever shown is in the log of every leader.
  void check_leader(const Node& n) {
    for (const auto& [sequence, state] : committed_)
      require(holds(*n.db, sequence, state.first),
              "a leader lacks a committed write");
  }

  auto settled() -> bool {
    const auto entry = store_.read({});
    const auto leader = nodes_.find(entry->record.leader);
    if (leader == nodes_.end() || !leader->second.core->leads()) return false;
    const auto head = leader->second.db->durable_sequence();
    return std::ranges::all_of(nodes_, [&](const auto& e) {
      const auto& n = e.second;
      return n.db->durable_sequence() == head && n.core->shown() == head &&
             n.db->snapshot().marker() == leader->second.db->snapshot().marker();
    });
  }

  // --- The controller, on an unreliable network -----------------------------

  void control() {
    const auto entry = store_.read({});
    const auto& record = entry->record;
    const auto leader = nodes_.find(record.leader);
    if (leader != nodes_.end() && leader->second.core->leads() &&
        leader->second.core->term() == record.term)
      check_leader(leader->second);
    if (record.leader.empty()) return elect(record);
    const auto& core = *nodes_.at(record.leader).core;
    // A leader that fails while it is promoted does not lead in that term.
    patience_ = core.leads() ? 0 : patience_ + 1;
    const auto lost = patience_ > 30;
    if (!lost && !chance(faults_.raise)) return;
    ++seen["raise"];
    patience_ = 0;
    (void)store_.swap(entry->version, raise(record), {});
    promises_.clear();
  }

  void elect(const TermRecord& record) {
    const auto term = record.term;
    for (const auto& member : record.members) {
      if (promises_.contains(member) || chance(faults_.lost)) continue;
      request("controller", member,
              wire::encode(wire::RequestMessage{term, wire::PromiseRequest{}}),
              [this, term, member](const std::optional<Bytes>& bytes) {
                if (bytes) promised(term, member, *bytes);
              });
    }
  }

  void promised(std::uint64_t term, const std::string& member,
                const Bytes& bytes) {
    const auto reply = wire::decode_reply<wire::PromiseRequest>(bytes);
    const auto& message = std::get<0>(reply);
    const auto* promise = std::get_if<wire::PromiseReply>(&message.body);
    const auto entry = store_.read({});
    const auto& record = entry->record;
    if (promise == nullptr || record.term != term || !record.leader.empty())
      return;
    promises_[member] = *promise;
    if (promises_.size() * 2 <= record.members.size()) return;
    // The highest of those that promised ranks as high as a majority.
    std::optional<std::pair<Rank, std::string>> best;
    for (const auto& [id, p] : promises_) {
      const auto r = rank(record, p.durable_sequence, p.markers);
      if (!best || r > best->first) best = {r, id};
    }
    if (!promises_.at(best->second).can_lead) return promises_.clear();
    const auto next = name(record, term, best->second);
    if (next) (void)store_.swap(entry->version, *next, {});
  }

  struct Waiting {
    std::string node;
    std::function<void(std::optional<Bytes>)> done;
  };

  std::mt19937_64 rng_;
  Faults faults_;
  std::filesystem::path dir_;
  Time now_{};
  MemoryTermStore store_;
  std::map<std::string, Node> nodes_;
  std::vector<Event> events_;
  std::map<Ticket, Waiting> waiting_;
  Ticket tickets_{0};
  std::map<std::string, wire::PromiseReply> promises_;
  std::map<std::uint64_t, std::pair<ChangeMarker, std::string>> committed_;
  std::map<std::string, std::uint64_t> highest_shown_;
  int writes_{0};
  int patience_{0};  // times in a row that the controller saw no leader
};

}  // namespace bytecask::cluster::simulation

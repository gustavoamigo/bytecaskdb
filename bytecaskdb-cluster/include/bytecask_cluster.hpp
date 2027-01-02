// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// bytecaskdb-cluster: any node of a cluster commits through one leader.
// docs/cluster_design.md, *The public interface*. C++20, on bytecask.hpp alone.
//
// Node and Transport are not here yet: these are the term record and its store,
// and the types that the messages between nodes (src/wire.cppm) share with Node.

#pragma once

#include <bytecask.hpp>

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace bytecask::cluster {

// A point in one history. `marker` is the history's marker at `sequence`.
struct Position {
  std::uint64_t sequence{0};
  ChangeMarker marker{};
  friend auto operator==(const Position&, const Position&) noexcept
      -> bool = default;
};

enum class Ack : std::uint8_t {
  // The leader and the calling node have synced it. A failover can lose it.
  Caller,
  // A majority of the members has synced it, and the leader's marker. No
  // failover loses it.
  Majority,
};

enum class Outcome : std::uint8_t {
  Committed,   // satisfied the requested Ack level
  Conflict,    // refused on a majority-confirmed leader state
  TooOld,      // refused, plan with base, on a majority-confirmed leader state
  NotApplied,  // nothing was written, and nothing will be
  Unknown,     // applied once or not at all
};

// Who leads the present term, which markers were registered, and who the
// members are. Only Node and its controller change it.
struct TermRecord {
  std::uint64_t term{0};
  std::string leader;  // empty: none named yet
  // term -> registered marker. The newest 32 after a prune.
  std::map<std::uint64_t, ChangeMarker> markers;
  std::vector<std::string> members;
  std::vector<std::string> previous;  // members before the last change
  // The next number for a node that was never a member, and the numbers given so
  // far (1..32,767). An entry is never removed, and a number never given again.
  std::uint16_t next_node_number{1};
  std::map<std::string, std::uint16_t> node_numbers;
  friend auto operator==(const TermRecord&, const TermRecord&) -> bool = default;
};

// Keeps the one TermRecord of a cluster. Reads and swaps are linearizable. May be
// called from several threads at once. A failure is an answer, nullopt or Unknown,
// and not an exception. tests/term_store_conformance.h checks an implementation.
class TermStore {
public:
  struct Entry {
    TermRecord record;
    std::string version;
  };
  enum class Swapped { Yes, No, Unknown };

  TermStore() = default;
  TermStore(const TermStore&) = delete;
  auto operator=(const TermStore&) -> TermStore& = delete;
  virtual ~TermStore();

  // The latest record: it includes every swap that has returned Yes, and all that
  // an earlier read has shown. No record: term 0 and an empty version. nullopt if
  // the store cannot say within `timeout`.
  [[nodiscard]] virtual auto read(std::chrono::milliseconds timeout)
      -> std::optional<Entry> = 0;

  // Stores `next` if the record is still at `version`, or if there is none and
  // `version` is empty. A version never comes back, also if an earlier record
  // does. Unknown: it may have stored it, or may still do so.
  [[nodiscard]] virtual auto swap(const std::string& version,
                                  const TermRecord& next,
                                  std::chrono::milliseconds timeout)
      -> Swapped = 0;
};

// Where a new term record starts to count. Named, so that the two cannot be
// swapped. Both are 1 but after a lost record.
struct RecordStart {
  std::uint64_t first_term{1};
  std::uint16_t first_node_number{1};
};

}  // namespace bytecask::cluster

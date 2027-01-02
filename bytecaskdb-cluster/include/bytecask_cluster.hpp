// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// bytecaskdb-cluster: any node of a cluster commits through one leader.
// docs/cluster_design.md, *The public interface*. C++20, on bytecask.hpp alone.
//
// Node, TermStore and Transport are not here yet: these are the types that the
// messages between nodes (src/wire.cppm) share with them.

#pragma once

#include <bytecask.hpp>

#include <cstdint>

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

}  // namespace bytecask::cluster

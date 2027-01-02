// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The changes of the term record, and how logs rank by it. No I/O: each function
// takes the record as read and returns the one to swap in at that version.
// docs/cluster_design.md, *The term record* and *Which log is the best*.
// Internal to the package.

#pragma once

#include <bytecask_cluster.hpp>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace bytecask::cluster {

inline constexpr std::uint16_t kMaxNodeNumber = 32'767;
inline constexpr std::size_t kMarkersKept = 32;

// Why there is nothing to swap in.
enum class NoChange : std::uint8_t {
  Done,           // the record has it already
  OtherTerm,      // the record is in another term
  OtherLeader,    // the term has another leader, or none
  OtherMarker,    // the term has a marker, and it is another one
  NotRegistered,  // the term has no marker yet
  NotMember,      // the node to name is not a member
  Exhausted,      // no node number is left for a new member
};

// The record to swap in, or why there is none.
using NextRecord = std::variant<TermRecord, NoChange>;

[[nodiscard]] auto is_member(const TermRecord& record, std::string_view node)
    -> bool;

// The first record of a cluster. Throws std::invalid_argument unless there are 1
// to 32,767 members, all different and none empty, `leader` is one of them, and
// both values of `start` are at least 1 and leave a number for each member and a
// next term.
[[nodiscard]] auto first_record(std::string leader,
                                std::vector<std::string> members,
                                RecordStart start) -> TermRecord;

// Recovery: raise and name in one change. Safe only while every node and every
// controller is stopped. Throws std::invalid_argument if `leader` is no member,
// and what raise() throws.
[[nodiscard]] auto recovered(const TermRecord& record, std::string leader)
    -> TermRecord;

// --- The controller -------------------------------------------------------

// Throws std::overflow_error if no term is left.
[[nodiscard]] auto raise(const TermRecord& record) -> TermRecord;

// `term` is the one the promises were made for. The caller has checked that they
// allow this leader.
[[nodiscard]] auto name(const TermRecord& record, std::uint64_t term,
                        std::string_view leader) -> NextRecord;

// --- The leader `self` of `term`. Each refuses a record that has moved on. --

[[nodiscard]] auto register_marker(const TermRecord& record, std::uint64_t term,
                                   std::string_view self, ChangeMarker marker)
    -> NextRecord;

// The caller has checked that a majority of the present members, and of the next
// ones, holds its marker and everything up to its committed position.
// `node` must not be empty.
[[nodiscard]] auto add_member(const TermRecord& record, std::uint64_t term,
                              std::string_view self, std::string_view node)
    -> NextRecord;
// As add_member. Throws std::invalid_argument if `node` is `self`.
[[nodiscard]] auto remove_member(const TermRecord& record, std::uint64_t term,
                                 std::string_view self, std::string_view node)
    -> NextRecord;

// Keeps the newest kMarkersKept markers. The caller knows that its own one is
// committed on a majority of the members.
[[nodiscard]] auto prune(const TermRecord& record, std::uint64_t term,
                         std::string_view self) -> NextRecord;

// --- Ranking --------------------------------------------------------------

// Compared by term, then by sequence.
struct Rank {
  std::uint64_t term{0};  // 0: the record holds no marker of this log
  std::uint64_t sequence{0};
  friend auto operator<=>(const Rank&, const Rank&) noexcept = default;
};

// The last sequence of the history that `marker` ends.
[[nodiscard]] constexpr auto last_before(ChangeMarker marker) noexcept
    -> std::uint64_t {
  return marker.since_sequence == 0 ? 0 : marker.since_sequence - 1;
}

// `markers` is ascending, and none is above `durable_sequence`.
[[nodiscard]] auto rank(const TermRecord& record, std::uint64_t durable_sequence,
                        std::span<const ChangeMarker> markers) -> Rank;

// --- Comparing two logs ---------------------------------------------------

// What a database holds. Markers ascend, and none is above `durable_sequence`.
struct Log {
  std::uint64_t durable_sequence{0};
  std::vector<ChangeMarker> markers;
};

// How far two logs are the same.
[[nodiscard]] auto agreement(const Log& a, const Log& b) -> std::uint64_t;

}  // namespace bytecask::cluster

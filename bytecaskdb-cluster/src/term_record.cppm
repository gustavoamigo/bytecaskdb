// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The changes of the term record, and how logs rank by it. No I/O: each function
// takes the record as read and returns the one to swap in at that version.
// docs/cluster_design.md, *The term record* and *Which log is the best*.
// Internal to the package.

module;

#include <bytecask_cluster.hpp>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <limits>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module bytecask.cluster.term_record;

export namespace bytecask::cluster {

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
using NextRecord = std::expected<TermRecord, NoChange>;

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

// --- Comparing logs -------------------------------------------------------

// Where a log ends and the markers in it: what a node reports of itself. Markers
// ascend, and none is above `durable_sequence`.
struct Log {
  std::uint64_t durable_sequence{0};
  std::vector<ChangeMarker> markers;
};

// How far two logs are the same.
[[nodiscard]] auto agreement(const Log& a, const Log& b) -> std::uint64_t;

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

}  // namespace bytecask::cluster

namespace bytecask::cluster {

namespace {

// Why `self` may not change the record as the leader of `term`, if it may not.
auto not_leading(const TermRecord& record, std::uint64_t term,
                 std::string_view self) -> std::optional<NoChange> {
  if (record.term != term) return NoChange::OtherTerm;
  if (self.empty() || record.leader != self) return NoChange::OtherLeader;
  return std::nullopt;
}

auto not_registered(const TermRecord& record, std::uint64_t term,
                    std::string_view self) -> std::optional<NoChange> {
  if (const auto no = not_leading(record, term, self)) return no;
  if (!record.markers.contains(term)) return NoChange::NotRegistered;
  return std::nullopt;
}

auto next_term(std::uint64_t term) -> std::uint64_t {
  if (term == std::numeric_limits<std::uint64_t>::max()) {
    throw std::overflow_error{"term record: no term is left"};
  }
  return term + 1;
}

}  // namespace

auto is_member(const TermRecord& record, std::string_view node) -> bool {
  return std::ranges::find(record.members, node) != record.members.end();
}

auto first_record(std::string leader, std::vector<std::string> members,
                  RecordStart start) -> TermRecord {
  if (members.empty() || members.size() > kMaxNodeNumber) {
    throw std::invalid_argument{"term record: needs 1 to 32,767 members"};
  }
  if (std::ranges::find(members, std::string{}) != members.end()) {
    throw std::invalid_argument{"term record: a member id is empty"};
  }
  if (std::set<std::string_view>(members.begin(), members.end()).size() !=
      members.size()) {
    throw std::invalid_argument{"term record: a member is listed twice"};
  }
  if (start.first_term < 1 ||
      start.first_term == std::numeric_limits<std::uint64_t>::max()) {
    throw std::invalid_argument{
        "term record: first_term must be at least 1, and leave a next one"};
  }
  if (start.first_node_number < 1 ||
      start.first_node_number + members.size() - 1 > kMaxNodeNumber) {
    throw std::invalid_argument{
        "term record: node numbers must be in 1 to 32,767"};
  }
  TermRecord record;
  record.term = start.first_term;
  record.leader = std::move(leader);
  record.members = std::move(members);
  record.next_node_number = start.first_node_number;
  for (const auto& member : record.members) {
    record.node_numbers.emplace(member, record.next_node_number++);
  }
  if (!is_member(record, record.leader)) {
    throw std::invalid_argument{"term record: the leader is not a member"};
  }
  return record;
}

auto recovered(const TermRecord& record, std::string leader) -> TermRecord {
  if (!is_member(record, leader)) {
    throw std::invalid_argument{"term record: the leader is not a member"};
  }
  auto next = raise(record);
  next.leader = std::move(leader);
  return next;
}

auto raise(const TermRecord& record) -> TermRecord {
  auto next = record;
  next.term = next_term(record.term);
  next.leader.clear();
  return next;
}

auto name(const TermRecord& record, std::uint64_t term, std::string_view leader)
    -> NextRecord {
  if (record.term != term) return std::unexpected{NoChange::OtherTerm};
  if (!is_member(record, leader)) return std::unexpected{NoChange::NotMember};
  if (record.leader == leader) return std::unexpected{NoChange::Done};
  if (!record.leader.empty()) return std::unexpected{NoChange::OtherLeader};
  auto next = record;
  next.leader = leader;
  return next;
}

auto register_marker(const TermRecord& record, std::uint64_t term,
                     std::string_view self, ChangeMarker marker) -> NextRecord {
  if (const auto no = not_leading(record, term, self)) {
    return std::unexpected{*no};
  }
  if (const auto it = record.markers.find(term); it != record.markers.end()) {
    return std::unexpected{it->second == marker ? NoChange::Done
                                                : NoChange::OtherMarker};
  }
  auto next = record;
  next.markers.emplace(term, marker);
  return next;
}

auto add_member(const TermRecord& record, std::uint64_t term,
                std::string_view self, std::string_view node) -> NextRecord {
  if (node.empty()) {
    throw std::invalid_argument{"term record: a member id is empty"};
  }
  if (const auto no = not_registered(record, term, self)) {
    return std::unexpected{*no};
  }
  if (is_member(record, node)) return std::unexpected{NoChange::Done};
  auto next = record;
  std::string id{node};
  if (!next.node_numbers.contains(id)) {
    if (next.next_node_number > kMaxNodeNumber) {
      return std::unexpected{NoChange::Exhausted};
    }
    next.node_numbers.emplace(id, next.next_node_number++);
  }
  next.previous = record.members;
  next.members.push_back(std::move(id));
  return next;
}

auto remove_member(const TermRecord& record, std::uint64_t term,
                   std::string_view self, std::string_view node) -> NextRecord {
  if (node == self) {
    throw std::invalid_argument{"term record: a leader cannot remove itself"};
  }
  if (const auto no = not_registered(record, term, self)) {
    return std::unexpected{*no};
  }
  if (!is_member(record, node)) return std::unexpected{NoChange::Done};
  auto next = record;
  next.previous = record.members;
  std::erase(next.members, node);
  return next;
}

auto prune(const TermRecord& record, std::uint64_t term, std::string_view self)
    -> NextRecord {
  if (const auto no = not_registered(record, term, self)) {
    return std::unexpected{*no};
  }
  if (record.markers.size() <= kMarkersKept) {
    return std::unexpected{NoChange::Done};
  }
  // `term` is the record's term and no marker has a higher one, so its own stays.
  auto next = record;
  while (next.markers.size() > kMarkersKept) {
    next.markers.erase(next.markers.begin());
  }
  return next;
}

auto rank(const TermRecord& record, std::uint64_t durable_sequence,
          std::span<const ChangeMarker> markers) -> Rank {
  auto counts_to = durable_sequence;
  for (const auto& marker : markers | std::views::reverse) {
    const auto registered = std::ranges::find(
        record.markers, marker, [](const auto& entry) { return entry.second; });
    if (registered != record.markers.end()) {
      return {registered->first, counts_to};
    }
    // A leader that crashed before it registered: the log counts without it.
    counts_to = last_before(marker);
  }
  return {};
}

auto agreement(const Log& a, const Log& b) -> std::uint64_t {
  auto same = std::min(a.durable_sequence, b.durable_sequence);
  const auto [x, y] = std::ranges::mismatch(a.markers, b.markers);
  // The first marker that only one of them has.
  if (x != a.markers.end()) same = std::min(same, last_before(*x));
  if (y != b.markers.end()) same = std::min(same, last_before(*y));
  return same;
}

}  // namespace bytecask::cluster

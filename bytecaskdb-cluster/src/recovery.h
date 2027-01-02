// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// What `recover start` decides: which log to go on with after the term record or
// a majority of the disks is lost, or that the operator has to say more. No I/O.
// docs/cluster_design.md, *If the record or a majority of the disks is lost*.
// Internal to the package.

#pragma once

#include <bytecask_cluster.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace bytecask::cluster {

// What `recover inspect` reports of a directory that holds a complete database,
// after a pending swap. Markers ascend, and none is above `durable_sequence`.
struct Log {
  std::uint64_t durable_sequence{0};
  std::vector<ChangeMarker> markers;
};

// How far two logs are the same.
[[nodiscard]] auto agreement(const Log& a, const Log& b) -> std::uint64_t;

// What the operator gives if the record is gone. Left empty, recovery is refused.
struct GoneRecord {
  std::vector<std::string> members;  // after the last change that was Done
  // The list asked for since, or else the one before `members`. An empty list
  // says that there was never a change.
  std::optional<std::vector<std::string>> other;
  std::optional<std::uint64_t> first_term;
  std::optional<std::uint16_t> first_node_number;
};

struct RecoveryInput {
  std::variant<GoneRecord, TermRecord> record;
  std::map<std::string, Log> logs;    // node id -> its report
  std::set<std::string> lost;         // --lost, and a report of no database
  std::set<std::string> cannot_lead;  // opens, but cannot be started as leader
  // The nodes that an unfinished recovery held back, or chose while they were on
  // only one of the two lists, and did not empty yet: its StartFrom::not_emptied.
  // nullopt: the operator has not said, and recovery is refused.
  std::optional<std::set<std::string>> held_back;
  // The log to take if the rules do not decide, whatever is lost by it.
  std::optional<std::string> accept_loss;
};

// Nothing is lost and no record is written. The nodes and the controllers can be
// started, once the directories of `empty_first` are emptied.
struct StartNodes {
  std::vector<std::string> empty_first;
};

// Write `next`, and start `next.leader`. Start the other members but those of
// `hold_back`. Once the leader's marker is committed, empty the directories of
// `hold_back`, and start those nodes and the controllers.
struct StartFrom {
  TermRecord next;
  std::vector<std::string> hold_back;
  // All that must not go on with the log they have in a later recovery: `hold_back`,
  // a lost node that would be in it, and the leader if it was held back or is on
  // only one list. To be logged. It is held_back if recovery has to begin again
  // before the controllers run, without those that were emptied meanwhile.
  std::vector<std::string> not_emptied;
  // The node that is on only one of the two lists, to be logged. Empty if none.
  std::string on_one_list;
  bool accepted_loss{false};  // the rules did not decide: accept_loss did
};

struct RecoveryRefused {
  enum class Why : std::uint8_t {
    Missing,       // an input that the operator has to give
    Invalid,       // inputs that contradict each other, or name no such node
    NoReport,      // a member has neither a report nor --lost
    Undecided,     // commits may be lost: accept_loss has to name the log
    CannotCommit,  // with those held back, no majority would be left to start
  };
  Why why{Why::Invalid};
  std::string text;
};

using RecoveryDecision = std::variant<StartNodes, StartFrom, RecoveryRefused>;

[[nodiscard]] auto decide_recovery(const RecoveryInput& input)
    -> RecoveryDecision;

}  // namespace bytecask::cluster

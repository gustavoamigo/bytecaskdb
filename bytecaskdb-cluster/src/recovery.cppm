// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// What `recover start` decides: which log to go on with after the term record or
// a majority of the disks is lost, or that the operator has to say more. No I/O.
// docs/cluster_design.md, *If the record or a majority of the disks is lost*.
// Internal to the package.

module;

#include <bytecask_cluster.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

export module bytecask.cluster.recovery;

import bytecask.cluster.term_record;
import bytecask.cluster.wire;

export namespace bytecask::cluster {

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
  std::map<std::string, Log> logs;    // node id -> what `recover inspect` says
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

namespace bytecask::cluster {

namespace {

using Nodes = std::vector<std::string>;
using Why = RecoveryRefused::Why;

// Ends decide_recovery() from any depth below it. Never leaves this file.
struct Refuse {
  RecoveryRefused refusal;
};

[[noreturn]] void refuse(Why why, std::string text) {
  throw Refuse{{why, std::move(text)}};
}

auto contains(const Nodes& nodes, const std::string& node) -> bool {
  return std::ranges::find(nodes, node) != nodes.end();
}

auto majority(const Nodes& nodes) -> std::size_t { return nodes.size() / 2 + 1; }

// The nodes that are on one list only.
auto difference(Nodes a, Nodes b) -> Nodes {
  std::ranges::sort(a);
  std::ranges::sort(b);
  Nodes out;
  std::ranges::set_symmetric_difference(a, b, std::back_inserter(out));
  return out;
}

// The present list, and the one before or after it, if there was a change.
struct Lists {
  Nodes members;
  Nodes other;

  // Of two lists that differ by one node, every commit is on a majority of the
  // one with an odd number of nodes.
  [[nodiscard]] auto odd() const -> const Nodes& {
    return other.empty() || members.size() % 2 == 1 ? members : other;
  }
  [[nodiscard]] auto has(const std::string& node) const -> bool {
    return contains(members, node) || contains(other, node);
  }
};

auto lists_of(const RecoveryInput& input) -> Lists {
  if (const auto* record = std::get_if<TermRecord>(&input.record)) {
    return {record->members, record->previous};
  }
  const auto& gone = std::get<GoneRecord>(input.record);
  if (gone.members.empty() || !gone.other) {
    refuse(Why::Missing, "the record is gone: both member lists are needed");
  }
  if (!gone.first_term || !gone.first_node_number) {
    refuse(Why::Missing,
           "the record is gone: first_term and first_node_number are needed");
  }
  for (const auto& list : {gone.members, *gone.other}) {
    if (contains(list, "") ||
        std::set<std::string>(list.begin(), list.end()).size() != list.size()) {
      refuse(Why::Invalid, "a member list has an empty id, or one id twice");
    }
  }
  return {gone.members, *gone.other};
}

void check_names(const RecoveryInput& input, const Lists& lists) {
  if (!input.held_back) {
    refuse(Why::Missing,
           "say which nodes an unfinished recovery held back, or none");
  }
  if (!lists.other.empty() &&
      difference(lists.members, lists.other).size() != 1) {
    refuse(Why::Invalid, "the two member lists do not differ by one node");
  }
  for (const auto& held : *input.held_back) {
    if (!lists.has(held)) {
      refuse(Why::Invalid, held + " is held back, and on no member list");
    }
  }
  for (const auto& [node, log] : input.logs) {
    if (input.lost.contains(node)) {
      refuse(Why::Invalid, node + " has a report, and is said to be lost");
    }
    if (!wire::valid_history(log.durable_sequence, log.markers)) {
      refuse(Why::Invalid, "the report of " + node + " has impossible markers");
    }
  }
  for (const auto& node : input.cannot_lead) {
    if (!lists.has(node) || !input.logs.contains(node)) {
      refuse(Why::Invalid, node + " cannot lead, and has no report or is on no "
                                  "member list");
    }
  }
  if (const auto& node = input.accept_loss) {
    if (!lists.has(*node) || !input.logs.contains(*node)) {
      refuse(Why::Invalid, "the log to take is that of " + *node +
                               ", which has no report or is on no member list");
    }
    if (input.cannot_lead.contains(*node)) {
      refuse(Why::Invalid, "the log to take is that of " + *node +
                               ", which cannot lead");
    }
  }
}

// The rules for one member list. A node without a log is a missing one.
class Choice {
public:
  // `may_lead`: the list that the record will have. A leader has to be on it.
  // `first`: those to take of equally good logs, as nobody has to wait for a node
  // to be held back that is chosen.
  Choice(const RecoveryInput& input, const Nodes& list, const Nodes& may_lead,
         const Nodes& first = {})
      : input_{input}, list_{list}, may_lead_{may_lead} {
    for (const auto& node : list) {
      if (const auto it = input.logs.find(node); it != input.logs.end()) {
        logs_.emplace_back(node, it->second);
      } else if (!input.lost.contains(node)) {
        refuse(Why::NoReport, "no report of " + node +
                                  ", and it is not said to be lost");
      }
    }
    std::ranges::stable_partition(
        logs_, [&](const Entry& e) { return contains(first, e.node); });
  }

  // Whether a majority holds this marker.
  [[nodiscard]] auto committed(ChangeMarker marker) const -> bool {
    const auto holders = std::ranges::count_if(logs_, [&](const Entry& e) {
      return std::ranges::find(e.log.get().markers, marker) !=
             e.log.get().markers.end();
    });
    return static_cast<std::size_t>(holders) >= majority(list_);
  }

  // *Which log is the best*. nullopt if no log that can lead has a marker that the
  // record holds: the logs then have to be compared with each other.
  [[nodiscard]] auto by_rank(const TermRecord& record) const
      -> std::optional<std::string> {
    const auto rank_of = [&](const Entry& e) {
      return rank(record, e.log.get().durable_sequence, e.log.get().markers);
    };
    const Entry* best = nullptr;
    for (const auto& e : logs_) {
      if (can_lead(e) && (best == nullptr || rank_of(e) > rank_of(*best))) {
        best = &e;
      }
    }
    if (best == nullptr || rank_of(*best).term == 0) return std::nullopt;
    // Those that rank higher cannot lead. A majority has to do without them.
    const auto behind = std::ranges::count_if(logs_, [&](const Entry& e) {
      return rank_of(e) <= rank_of(*best);
    });
    if (static_cast<std::size_t>(behind) < majority(list_)) {
      refuse(Why::Undecided,
             "the best log that can lead is that of " + best->node +
                 ", and no majority of the members has data that ranks no higher");
    }
    return best->node;
  }

  // What a majority has in common.
  [[nodiscard]] auto by_agreement() const -> std::string {
    if (logs_.size() < majority(list_)) {
      refuse(Why::Undecided, "no majority of the members has data");
    }
    const auto same = agreeing_furthest();
    const bool missing = logs_.size() < list_.size();
    if (missing && !on_one_history()) {
      refuse(Why::Undecided, "a log is missing, and the others differ");
    }
    const Entry* longest = nullptr;
    for (const auto* e : same) {
      if (can_lead(*e) && (longest == nullptr || length(*e) > length(*longest))) {
        longest = e;
      }
    }
    const auto is_longer = [&](const Entry* e) {
      return longest == nullptr || length(*e) > length(*longest);
    };
    // Only a log that cannot lead, or is on no list to write, was passed over.
    for (const auto* e : same) {
      if (!is_longer(e)) continue;
      if (!contains(may_lead_, e->node)) {
        refuse(Why::Undecided, "the log to take is that of " + e->node +
                                   ", which is not a member");
      }
      if (missing || longest == nullptr) {
        refuse(Why::Undecided, "the log to take is that of " + e->node +
                                   ", which cannot lead");
      }
    }
    return longest->node;
  }

private:
  struct Entry {
    std::string node;
    std::reference_wrapper<const Log> log;  // of input_
  };

  [[nodiscard]] static auto length(const Entry& e) -> std::uint64_t {
    return e.log.get().durable_sequence;
  }

  [[nodiscard]] auto can_lead(const Entry& e) const -> bool {
    return !input_.cannot_lead.contains(e.node) && contains(may_lead_, e.node);
  }

  // The logs that are the same up to the furthest point that a majority shares.
  // Being the same up to a point divides the logs into groups, and only one can
  // be a majority: any majority out of it agrees as far.
  [[nodiscard]] auto agreeing_furthest() const -> std::vector<const Entry*> {
    const Entry* one = nullptr;
    std::uint64_t furthest = 0;
    for (const auto& e : logs_) {
      std::vector<std::uint64_t> shared;
      for (const auto& o : logs_) shared.push_back(agreement(e.log, o.log));
      std::ranges::sort(shared, std::greater{});
      const auto with_majority = shared[majority(list_) - 1];
      if (one == nullptr || with_majority > furthest) {
        one = &e;
        furthest = with_majority;
      }
    }
    std::vector<const Entry*> group;
    for (const auto& e : logs_) {
      if (agreement(one->log, e.log) >= furthest) group.push_back(&e);
    }
    return group;
  }

  [[nodiscard]] auto on_one_history() const -> bool {
    return std::ranges::all_of(logs_, [&](const Entry& a) {
      return std::ranges::all_of(logs_, [&](const Entry& b) {
        return agreement(a.log, b.log) == std::min(length(a), length(b));
      });
    });
  }

  const RecoveryInput& input_;
  const Nodes& list_;
  const Nodes& may_lead_;
  std::vector<Entry> logs_;
};

auto choose(const RecoveryInput& input, const Lists& lists) -> std::string {
  Nodes first{input.held_back->begin(), input.held_back->end()};
  if (const auto* record = std::get_if<TermRecord>(&input.record)) {
    const Choice members{input, lists.members, lists.members, first};
    if (const auto best = members.by_rank(*record)) return *best;
    return Choice{input, lists.odd(), lists.members, first}.by_agreement();
  }
  if (!lists.other.empty()) {
    std::ranges::copy(difference(lists.members, lists.other),
                      std::back_inserter(first));
  }
  return Choice{input, lists.odd(), lists.odd(), first}.by_agreement();
}

auto decide(const RecoveryInput& input) -> RecoveryDecision {
  const auto lists = lists_of(input);
  check_names(input, lists);
  const auto* record = std::get_if<TermRecord>(&input.record);

  // Also if the record is gone, and the log of one of them is not needed.
  const Choice members{input, lists.members, lists.members};
  if (record != nullptr) {
    const auto own = record->markers.find(record->term);
    if (own != record->markers.end() && members.committed(own->second)) {
      StartNodes out;
      for (const auto& held : *input.held_back) {
        const auto log = input.logs.find(held);
        const bool follows =
            log != input.logs.end() &&
            std::ranges::find(log->second.markers, own->second) !=
                log->second.markers.end();
        if (contains(lists.members, held) && !follows) {
          out.empty_first.push_back(held);
        }
      }
      return out;
    }
  }

  StartFrom out;
  std::string leader;
  try {
    leader = choose(input, lists);
  } catch (const Refuse& r) {
    if (r.refusal.why != Why::Undecided || !input.accept_loss) throw;
    leader = *input.accept_loss;
    out.accepted_loss = true;
  }

  if (record != nullptr) {
    if (!is_member(*record, leader)) {
      refuse(Why::Undecided, leader + " is not a member");
    }
    out.next = recovered(*record, leader);
  } else {
    const auto& gone = std::get<GoneRecord>(input.record);
    const auto& list =
        contains(lists.odd(), leader)
            ? lists.odd()
            : (lists.members.size() % 2 == 1 ? lists.other : lists.members);
    out.next = first_record(leader, list,
                            {.first_term = *gone.first_term,
                             .first_node_number = *gone.first_node_number});
    if (!lists.other.empty()) {
      // Vacuum may not have waited for it.
      out.on_one_list = difference(lists.members, lists.other).front();
    }
  }
  auto held = *input.held_back;
  held.insert(out.on_one_list);
  for (const auto& node : held) {
    if (!is_member(out.next, node)) continue;
    out.not_emptied.push_back(node);
    // One that is lost need not wait: it is started with an empty directory. Until
    // that is done, its old one may come back.
    if (node != leader && !input.lost.contains(node)) {
      out.hold_back.push_back(node);
    }
  }
  if (out.next.members.size() - out.hold_back.size() <
      majority(out.next.members)) {
    refuse(Why::CannotCommit,
           "with the nodes that are held back, no majority is left to start "
           "with " + leader);
  }
  return out;
}

}  // namespace

auto decide_recovery(const RecoveryInput& input) -> RecoveryDecision {
  try {
    return decide(input);
  } catch (const Refuse& r) {
    return r.refusal;
  } catch (const std::invalid_argument& e) {
    return RecoveryRefused{Why::Invalid, e.what()};
  } catch (const std::overflow_error& e) {
    return RecoveryRefused{Why::Invalid, e.what()};
  }
}

}  // namespace bytecask::cluster

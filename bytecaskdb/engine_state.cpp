// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — TransientEngineState: the mutable engine state the write path builds and freezes

module;
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

module bytecask;

namespace bytecask {

TransientEngineState::TransientEngineState(
    KeyDirTransient key_dir,
    TransientU32Table<std::shared_ptr<DataFile>> files,
    FileStatsTransient file_stats,
    std::optional<std::uint32_t> active_file_id, std::uint64_t next_seq, std::uint64_t durable_seq,
    std::uint64_t sync_requested_seq,
    std::uint64_t max_vacuum_floor,
    Mode mode, bool degraded, std::string degraded_reason,
    std::shared_ptr<const std::vector<ChangeMarker>> change_markers,
    std::size_t scratch_bytes)
    : key_dir_{std::move(key_dir)}, files_{std::move(files)},
      file_stats_{std::move(file_stats)}, active_file_id_{active_file_id},
      next_seq_{next_seq}, base_seq_{next_seq},
      durable_seq_{durable_seq}, sync_requested_seq_{sync_requested_seq},
      max_vacuum_floor_{max_vacuum_floor},
      mode_{mode}, degraded_{degraded},
      degraded_reason_{std::move(degraded_reason)},
      change_markers_{std::move(change_markers)},
      scratch_bytes_{scratch_bytes} {}

auto EngineState::transient() const -> TransientEngineState {
  auto t = TransientEngineState{
      key_dir.transient(), files.transient(), file_stats.transient(),
      active_file_id, next_seq, durable_seq,
      sync_requested_seq, max_vacuum_floor, mode, degraded, degraded_reason,
      change_markers, scratch_bytes};
  t.recent_writes_ = recent_writes;
  t.vacuum_copy_ = vacuum_copy;
  return t;
}

void TransientEngineState::record_writes(const WritePlan &plan) {
  if (!recent_writes_) return;
  recent_writes_->record(plan.checks_, next_seq_ - 1,
                         [&](auto &&f) { plan.for_each_point_key(f); });
}

void TransientEngineState::raise_recent_floor() {
  if (!recent_writes_) return;
  recent_writes_->raise_floor(next_seq_ > 0 ? next_seq_ - 1 : 0);
}

void TransientEngineState::append_marker(ChangeMarker m) {
  auto list = change_markers_ ? *change_markers_ : std::vector<ChangeMarker>{};
  list.push_back(m);
  change_markers_ =
      std::make_shared<const std::vector<ChangeMarker>>(std::move(list));
}

void TransientEngineState::apply_change_marker(std::uint64_t sequence,
                                               std::uint64_t id) {
  const auto sz = change_marker_size(EntryType::ChangeMarker);
  file_stats_.patch(active_file_id(),
                    {.total_added = sz, .change_marker_added = sz,
                     .min_sequence = sequence, .max_sequence = sequence});
  if (sequence >= next_seq_) next_seq_ = sequence + 1;
  append_marker({sequence, id});
}

namespace {
// The write index SnapshotCheck::changed takes for a guard's key, which no
// write of the plan names.
constexpr std::size_t kGuard = std::numeric_limits<std::size_t>::max();

// What a check class answers for a key or a range. Unknown: the answer
// needs deletes the log no longer holds, and the plan is TooOld.
enum class Change : std::uint8_t { Unchanged, Changed, Unknown };

auto change_if(bool changed) noexcept -> Change {
  return changed ? Change::Changed : Change::Unchanged;
}

// The delete log's answer: no answer when the read point is below its
// horizon.
auto change_of(std::optional<bool> removed) noexcept -> Change {
  if (!removed) return Change::Unknown;
  return change_if(*removed);
}
} // namespace

// A plan without a base: only ensure_present and ensure_absent, which
// check_plan answers from the head alone. It has no unchanged guards or
// range guards (refused at build time) and no W-W check.
class TransientEngineState::NoBaseCheck {
public:
  static constexpr bool kHasBase = false;
  [[nodiscard]] static auto admit() noexcept -> Verdict { return Verdict::Holds; }
};

// A plan built from a snapshot: it must have been read on this history
// (snap's marker matches head's at snap_seq, and snap_seq is below head's
// next sequence). Then a key changed if the snapshot and the head disagree on
// its entry's sequence, absent in both being agreement.
template <typename KeyDir>
class TransientEngineState::SnapshotCheck {
public:
  static constexpr bool kHasBase = true;
  SnapshotCheck(const CheckedHead<KeyDir> &head, const WritePlan &plan,
                const EngineState &snap) noexcept
      : head_{head}, plan_{plan}, snap_{snap} {}

  [[nodiscard]] auto admit() const -> Verdict {
    const auto snap_seq = snap_.next_seq - 1;
    if (snap_seq >= head_.next_seq) return Verdict::TooOld;
    if (marker_at(head_.change_markers, snap_seq) != snap_.marker_at(snap_seq))
      return Verdict::TooOld;
    return Verdict::Holds;
  }

  // write_index is the key's write in the plan, or kGuard for a guard's key.
  [[nodiscard]] auto changed(std::span<const std::byte> key,
                             const std::optional<KeyDirEntry> &cur,
                             std::size_t write_index) const -> Change {
    const auto then = write_index == kGuard
                          ? kd_get(snap_.key_dir, key, snap_.kd_ctx())
                          : plan_.snapshot_entry(write_index, key);
    return change_if(sequence_or_zero(then) != sequence_or_zero(cur));
  }

  [[nodiscard]] auto range_changed(std::span<const std::byte> from,
                                   std::span<const std::byte> to,
                                   std::uint64_t &rests_on) const -> Change {
    const auto change = kd_first_change(head_.key_dir, head_.ctx,
                                        snap_.key_dir, snap_.kd_ctx(), from, to,
                                        snap_.same_open(head_.recent_writes));
    if (!change) return Change::Unchanged;
    // A key deleted since the snapshot, by del or by a range tombstone, left
    // no entry to carry a sequence, so a retry has to see the head's latest.
    rests_on = change->sequence.value_or(head_.next_seq - 1);
    return Change::Changed;
  }

private:
  static auto sequence_or_zero(const std::optional<KeyDirEntry> &e) noexcept
      -> std::uint64_t {
    return e ? e->sequence() : 0;
  }
  const CheckedHead<KeyDir> &head_;
  const WritePlan &plan_;
  const EngineState &snap_;
};

// A plan built from a read point (R, M). It must have been read on this
// history: M is the head's marker at R, and R below the head's next
// sequence. Then a present key changed if its entry is above R; an absent
// one if a delete since R named it, staged by this transient's earlier
// slots or logged in `deletes`. Only that last question needs the log to
// cover R.
template <typename KeyDir>
class TransientEngineState::SequenceCheck {
public:
  static constexpr bool kHasBase = true;
  SequenceCheck(const CheckedHead<KeyDir> &head, std::uint64_t read_seq,
                ChangeMarker marker, const DeleteLog &deletes) noexcept
      : head_{head}, read_seq_{read_seq}, marker_{marker}, deletes_{deletes} {}

  // A sequence names a state only within one history: a crash or a
  // failover gives the same sequences to other writes.
  [[nodiscard]] auto admit() const -> Verdict {
    if (read_seq_ >= head_.next_seq) return Verdict::TooOld;
    if (marker_at(head_.change_markers, read_seq_) != marker_)
      return Verdict::TooOld;
    return Verdict::Holds;
  }

  // A present key changed if its entry is newer: nothing but a write gives
  // an entry a sequence, and vacuum keeps it. An absent one changed if a
  // delete since named it: a del of it or a del_range over it, whether or
  // not it was present then.
  [[nodiscard]] auto changed(std::span<const std::byte> key,
                             const std::optional<KeyDirEntry> &cur,
                             std::size_t /*write_index*/) const -> Change {
    if (cur) return change_if(cur->sequence() > read_seq_);
    if (head_.staged.removes(key)) return Change::Changed;
    return change_of(deletes_.removed(key, read_seq_, head_.base_seq));
  }

  [[nodiscard]] auto range_changed(std::span<const std::byte> from,
                                   std::span<const std::byte> to,
                                   std::uint64_t &rests_on) const -> Change {
    // Keys changed or inserted since R: present with a newer entry.
    for (auto it = kd_lower_bound(head_.key_dir, from, head_.ctx);
         it != std::default_sentinel; ++it) {
      auto [key_span, entry] = *it;
      if (Key{key_span} >= Key{to}) break;
      if (entry.sequence() > read_seq_) {
        rests_on = entry.sequence();
        return Change::Changed;
      }
    }
    // Keys a delete since R named, by del or by a range delete. They leave
    // no entry to carry a sequence, so a retry has to see the head's latest.
    // rests_on is set only on Changed, as SnapshotCheck sets it.
    const auto change =
        head_.staged.removes_any_in(from, to)
            ? Change::Changed
            : change_of(deletes_.removed_in(from, to, read_seq_,
                                            head_.base_seq));
    if (change == Change::Changed) rests_on = head_.next_seq - 1;
    return change;
  }

private:
  const CheckedHead<KeyDir> &head_;
  std::uint64_t read_seq_;
  ChangeMarker marker_;
  const DeleteLog &deletes_;
};

auto TransientEngineState::validate_preconditions(
    const WritePlan &plan, const DeleteLog &deletes, std::uint64_t &rests_on,
    bool defer_puts) const -> Verdict {
  const CheckedHead<KeyDirTransient> head{
      key_dir_, kd_ctx(), next_seq_, change_markers_.get(), removed_,
      base_seq_, recent_writes_.get()};
  return check_preconditions(head, plan, deletes, rests_on, defer_puts);
}

template <typename KeyDir>
auto TransientEngineState::check_preconditions(
    const CheckedHead<KeyDir> &head, const WritePlan &plan,
    const DeleteLog &deletes, std::uint64_t &rests_on, bool defer_puts)
    -> Verdict {
  return std::visit(
      [&](const auto &base) {
        using B = std::decay_t<decltype(base)>;
        if constexpr (std::is_same_v<B, WritePlan::NoBase>) {
          return check_plan(head, plan, NoBaseCheck{}, rests_on, defer_puts);
        } else if constexpr (std::is_same_v<B, WritePlan::SnapshotBase>) {
          return check_plan(
              head, plan,
              SnapshotCheck<KeyDir>{head, plan, *base.snap.state_}, rests_on,
              defer_puts);
        } else {
          return check_plan(
              head, plan,
              SequenceCheck<KeyDir>{head, base.read_seq, base.marker, deletes},
              rests_on, defer_puts);
        }
      },
      plan.base_.value);
}

namespace {
auto verdict_of(Change c) noexcept -> TransientEngineState::Verdict {
  switch (c) {
  case Change::Unchanged:
    return TransientEngineState::Verdict::Holds;
  case Change::Changed:
    return TransientEngineState::Verdict::Conflict;
  case Change::Unknown:
    return TransientEngineState::Verdict::TooOld;
  }
  return TransientEngineState::Verdict::TooOld;
}
} // namespace

template <typename KeyDir, typename Check>
auto TransientEngineState::check_plan(const CheckedHead<KeyDir> &head,
                                      const WritePlan &plan,
                                      const Check &check,
                                      std::uint64_t &rests_on,
                                      bool defer_puts) -> Verdict {
  if (const auto v = check.admit(); v != Verdict::Holds) return v;
  // The head's latest sequence: what an outcome rests on when the entry it
  // read has no sequence of its own (deleted, or absent).
  const auto head_latest = head.next_seq - 1;
  const auto read_seq_of = [&](const std::optional<KeyDirEntry> &cur) {
    return cur ? cur->sequence() : head_latest;
  };
  const auto lost = [&](const std::optional<KeyDirEntry> &cur) {
    rests_on = read_seq_of(cur);
    return Verdict::Conflict;
  };
  std::uint64_t held_on = 0;

  // 1. Point guards.
  for (const auto &[key, guard] : plan.guards_) {
    const std::span<const std::byte> key_span{key};
    const auto cur_entry = kd_get(head.key_dir, key_span, head.ctx);

    switch (guard.precondition) {
    case WritePlan::Precondition::MustExist:
      if (!cur_entry) return lost(std::nullopt);
      held_on = std::max(held_on, read_seq_of(cur_entry));
      break;
    case WritePlan::Precondition::MustBeAbsent:
      if (cur_entry) return lost(cur_entry);
      held_on = std::max(held_on, read_seq_of(cur_entry));
      break;
    case WritePlan::Precondition::MustBeUnchanged:
      // ensure_unchanged refuses a plan without a base at build time.
      if constexpr (Check::kHasBase) {
        switch (check.changed(key_span, cur_entry, kGuard)) {
        case Change::Unchanged:
          break;
        case Change::Changed:
          return lost(cur_entry);
        case Change::Unknown:
          return Verdict::TooOld;
        }
        held_on = std::max(held_on, read_seq_of(cur_entry));
      }
      break;
    case WritePlan::Precondition::None:
      break;
    }
  }

  if constexpr (Check::kHasBase) {
    // 2. Range guards. One that holds read keys absent from both states too,
    // which have no sequence: it rests on the head's latest.
    for (const auto &rg : plan.range_guards_) {
      if (const auto v = verdict_of(check.range_changed(rg.from, rg.to, rests_on));
          v != Verdict::Holds)
        return v;
      held_on = head_latest;
    }

    // 3. Implicit W-W check on all write keys. A key the head still maps to
    // the record it was resolved to (WritePlan::resolve_entries) is
    // unchanged: a location names one record, at or below the base. Asking
    // by location reads nothing; only a key that moved, or was not resolved,
    // is looked up by key. Skipped with defer_puts, set only for a plan of
    // snapshot puts alone, whose checks apply_puts_checked makes in the
    // descents that apply them.
    const auto point_change = [&](std::size_t i, const Bytes &key) {
      const std::span<const std::byte> key_span{key};
      const auto &at = plan.resolved_entry(i);
      if (at && kd_holds(head.key_dir, key_span, *at)) return Change::Unchanged;
      const auto cur_entry = kd_get(head.key_dir, key_span, head.ctx);
      const auto c = check.changed(key_span, cur_entry, i);
      if (c == Change::Changed) rests_on = read_seq_of(cur_entry);
      return c;
    };
    const auto to_check = defer_puts ? std::size_t{0} : plan.writes_.size();
    for (std::size_t i = 0; i < to_check; ++i) {
      const auto c = std::visit(
          [&](const auto &op) -> Change {
            using T = std::decay_t<decltype(op)>;
            if constexpr (std::is_same_v<T, WritePlan::RangeDel>) {
              return check.range_changed(op.from, op.to, rests_on);
            } else {
              return point_change(i, op.key);
            }
          },
          plan.writes_[i]);
      if (const auto v = verdict_of(c); v != Verdict::Holds) return v;
    }
  }

  rests_on = held_on;
  return Verdict::Holds;
}

auto WritePlan::writes() const -> std::vector<WriteOpView> {
  std::vector<WriteOpView> out;
  out.reserve(writes_.size());
  for (const auto &w : writes_) {
    std::visit(
        [&out](const auto &op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, PointPut>) {
            out.push_back({WriteOpKind::Put, op.key, op.value});
          } else if constexpr (std::is_same_v<T, PointDel>) {
            out.push_back({WriteOpKind::Del, op.key, {}});
          } else {
            out.push_back({WriteOpKind::RangeDel, op.from, op.to});
          }
        },
        w);
  }
  return out;
}

auto WritePlan::guards() const -> std::vector<GuardView> {
  std::vector<GuardView> out;
  out.reserve(guards_.size());
  for (const auto &[key, guard] : guards_) {
    switch (guard.precondition) {
    case Precondition::MustExist:
      out.push_back({GuardKind::Present, key});
      break;
    case Precondition::MustBeAbsent:
      out.push_back({GuardKind::Absent, key});
      break;
    case Precondition::MustBeUnchanged:
      out.push_back({GuardKind::Unchanged, key});
      break;
    case Precondition::None:
      break;
    }
  }
  return out;
}

auto WritePlan::range_guards() const -> std::vector<RangeGuardView> {
  std::vector<RangeGuardView> out;
  out.reserve(range_guards_.size());
  for (const auto &rg : range_guards_) {
    out.push_back({rg.from, rg.to});
  }
  return out;
}

void WritePlan::resolve_entries(std::shared_ptr<const EngineState> published) {
  if (!has_base()) return;
  const auto *snapshot = std::get_if<SnapshotBase>(&base_.value);
  // A snapshot from before a reopen: its locations mean nothing here, so the
  // plan stays unresolved and is checked and applied by key.
  if (snapshot &&
      !snapshot->snap.state_->same_open(published->recent_writes.get()))
    return;
  if (!snapshot) resolved_in_ = std::move(published);
  const auto &s = snapshot ? *snapshot->snap.state_ : *resolved_in_;
  // The published state may be newer than a read point. An entry above it is
  // a change since, not a location the check may take for unchanged. (Of
  // another history: the marker refuses the plan before any location is
  // asked.)
  const auto newest = snapshot ? KeyDirEntry::kMaxSequence
                               : std::get<SequenceBase>(base_.value).read_seq;
  resolved_.clear();
  resolved_.reserve(writes_.size());
  for (const auto &w : writes_) {
    std::visit(
        [&](const auto &op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, PointPut> ||
                        std::is_same_v<T, PointDel>) {
            auto entry = kd_get(s.key_dir, op.key, s.kd_ctx());
            if (entry && entry->sequence() > newest) entry.reset();
            resolved_.push_back(entry);
          } else {
            resolved_.emplace_back();
          }
        },
        w);
  }
}

namespace {
// Whether [from, to) holds exactly the keys that start with `from`: `to` is
// the smallest key above every such key. Such a range is probed by `from`
// itself (probe_prefix_length). Its bytes are `from`'s with the
// trailing 0xFF bytes dropped and the last one left raised by one.
auto is_prefix_range(std::span<const std::byte> from,
                     std::span<const std::byte> to) -> bool {
  auto n = from.size();
  while (n > 0 && from[n - 1] == std::byte{0xFF}) --n;
  if (n == 0 || to.size() != n) return false;
  return std::ranges::equal(from.first(n - 1), to.first(n - 1)) &&
         std::to_integer<unsigned>(to[n - 1]) ==
             std::to_integer<unsigned>(from[n - 1]) + 1;
}
}  // namespace

void WritePlan::prepare_validation(const EngineState &p,
                                   std::uint64_t generation,
                                   RecentWrites &recent,
                                   const DeleteLog &deletes) {
  auto &c = checks_;
  c.held = false;
  c.hashed = false;
  c.probes.clear();
  c.ranges.clear();
  c.writes.clear();
  c.prefixes.clear();
  c.generation = generation;
  c.seq = p.next_seq - 1;
  // The written keys are hashed here only once the table exists: before it,
  // the section records nothing, and a plan that slips in as it appears is
  // hashed by the section (RecentWrites::record).
  if (recent.has_table()) {
    RecentWrites::Lengths lengths{};
    const auto n = recent.lengths(lengths);
    c.writes.reserve(writes_.size());
    c.prefixes.reserve(writes_.size() * n);
    for_each_point_key([&](std::span<const std::byte> key) {
      c.writes.push_back(key_hash(key));
      for (const auto len : std::span{lengths}.first(n)) {
        if (key.size() >= len) c.prefixes.push_back(key_hash(key.first(len)));
      }
    });
    c.lengths = n;
    c.hashed = true;
  }

  // A plan with no writes appends nothing, and its rests_on needs the
  // section's answer (settle_unappended). A range delete changes keys the
  // table cannot name.
  if (writes_.empty() || has_range_delete()) return;
  // The same check the section makes, deferring the same writes to the
  // descents that apply them.
  const auto defer = TransientEngineState::can_apply_puts_checked(*this);
  c.writes_checked = !has_base() || !defer;
  // A plan with no guard and no write-write check left to make (no base, or
  // puts the descents check — which requires resolve_entries() to have seen
  // same_open, guaranteeing the snapshot is an ancestor on this open DB) has
  // nothing to read: it holds whatever happens, so no check is made and
  // nothing is probed.
  const auto checks_writes_at_p = has_base() && !defer;
  if (guards_.empty() && range_guards_.empty() && !checks_writes_at_p) {
    c.held = true;
    return;
  }
  // Each range guard is probed by a prefix all its keys share; a range
  // whose keys share no byte is left for the section.
  RecentWrites::Lengths registered{};
  const auto registered_n = recent.lengths(registered);
  c.ranges.reserve(range_guards_.size());
  for (const auto &rg : range_guards_) {
    const auto longest = range_prefix_length(rg.from, rg.to);
    if (longest == 0) return;
    const auto len = probe_prefix_length(
        longest, is_prefix_range(rg.from, rg.to),
        std::span{registered}.first(registered_n));
    c.ranges.push_back({key_hash(std::span{rg.from}.first(len)),
                        narrow<std::uint32_t>(len)});
  }
  std::uint64_t ignored = 0;
  // A published state stages nothing: its deletes are all in the log. An
  // empty set allocates nothing.
  const StagedRemovals none_staged;
  const TransientEngineState::CheckedHead<KeyDirTree> head{
      p.key_dir, p.kd_ctx(), p.next_seq, p.change_markers.get(), none_staged,
      p.next_seq, p.recent_writes.get()};
  if (TransientEngineState::check_preconditions(head, *this, deletes, ignored,
                                                defer) !=
      TransientEngineState::Verdict::Holds)
    return;
  c.probes.reserve(guards_.size() + writes_.size());
  for (const auto &[key, guard] : guards_) {
    if (guard.precondition != Precondition::None)
      c.probes.push_back(key_hash(key));
  }
  if (checks_writes_at_p) {
    for_each_point_key([&](std::span<const std::byte> key) {
      c.probes.push_back(key_hash(key));
    });
  }
  // The answer read something: the table must exist for the section to
  // tell whether it still holds. Allocated here, not under the lock.
  recent.ensure_table();
  c.held = true;
}

void WritePlan::prepare_paths(const EngineState &head,
                              std::uint64_t generation) {
  const auto ctx = head.kd_ctx();
  paths_.assign(writes_.size(), PreparedPath{});
  for (std::size_t i = 0; i < writes_.size(); ++i) {
    const auto resolved = resolved_entry(i).has_value();
    std::visit(
        [&](const auto &op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, PointPut>) {
            kd_prepare_path(head.key_dir, op.key, ctx, !resolved, paths_[i]);
          } else if constexpr (std::is_same_v<T, PointDel>) {
            // An unresolved delete erases by key, which reads the key to
            // find it: a path would not save that read.
            if (resolved)
              kd_prepare_path(head.key_dir, op.key, ctx, false, paths_[i]);
          }
        },
        writes_[i]);
  }
  paths_generation_ = generation;
}

auto WritePlan::snapshot_entry(std::size_t i, BytesView key) const
    -> std::optional<KeyDirEntry> {
  if (i < resolved_.size()) return resolved_[i];
  const auto &s = *std::get<SnapshotBase>(base_.value).snap.state_;
  return kd_get(s.key_dir, key, s.kd_ctx());
}

void TransientEngineState::prepare_write(
    const WritePlan &plan, std::vector<DataEntryView> &entries) const {
  const auto wc = plan.write_count();
  if (wc == 0) return;

  const bool multi = wc > 1;
  // No reserve: `entries` is the group's list, and an exact reserve per slot
  // would reallocate it for every slot. push_back grows it geometrically.

  auto seq = next_seq_;

  if (multi) {
    entries.push_back({seq++, EntryType::BulkBegin, {}, {}});
  }

  for (const auto &w : plan.writes_) {
    std::visit(
        [&entries, &seq](const auto &op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, WritePlan::PointPut>) {
            entries.push_back(
                {seq++, EntryType::Put,
                 std::span<const std::byte>{op.key},
                 std::span<const std::byte>{op.value}});
          } else if constexpr (std::is_same_v<T, WritePlan::PointDel>) {
            entries.push_back(
                {seq++, EntryType::Delete,
                 std::span<const std::byte>{op.key}, {}});
          } else {
            entries.push_back(
                {seq++, EntryType::RangeDel,
                 std::span<const std::byte>{op.from},
                 std::span<const std::byte>{op.to}});
          }
        },
        w);
  }

  if (multi) {
    entries.push_back({seq++, EntryType::BulkEnd, {}, {}});
  }
}

void TransientEngineState::apply_writes(
    const WritePlan &plan, std::span<const std::uint64_t> offsets) {
  PathFollow follow;
  const auto path = [&](std::size_t w) { return plan.path(w); };
  std::size_t io_idx = 0;
  const auto wc = plan.write_count();
  const bool multi = wc > 1;
  const auto batch_start_seq = next_seq_;
  constexpr auto kMarker = marker_size(EntryType::BulkBegin);

  // Account for BulkBegin marker.
  if (multi) {
    file_stats_.patch(active_file_id(),
                      {.total_added = kMarker, .marker_added = kMarker});
    ++next_seq_;
    ++io_idx;
  }

  for (std::size_t w_idx = 0; w_idx < plan.writes_.size(); ++w_idx) {
    std::visit(
        [&](const auto &op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, WritePlan::PointPut>) {
            const std::span<const std::byte> key_span{op.key};
            const auto val_size = narrow<std::uint32_t>(op.value.size());
            note_pending(offsets[io_idx], next_seq_, key_span, val_size);
            const auto entry = KeyDirEntry::make(next_seq_, offsets[io_idx],
                                                 active_file_id(), val_size);
            // An update of a key still at the snapshot's record goes by that
            // location and reads nothing; anything else is placed by key.
            const auto &at = plan.resolved_entry(w_idx);
            const bool by_location =
                at && kd_put_at(key_dir_, key_span, *at, entry, path(w_idx),
                                follow);
            const auto existing =
                by_location ? std::optional{kd_hit(*at)}
                            : kd_put(key_dir_, key_span, entry, kd_ctx(),
                                     path(w_idx), follow);
            if (existing) {
              const auto dec =
                  entry_size(key_span.size(), existing->value_size());
              file_stats_.patch(existing->file_id(), {.live_removed = dec});
            }
            const auto sz = entry_size(key_span.size(), val_size);
            file_stats_.patch(active_file_id(), {.live_added = sz, .total_added = sz});
            ++next_seq_;
            ++io_idx;
          } else if constexpr (std::is_same_v<T, WritePlan::PointDel>) {
            const std::span<const std::byte> key_span{op.key};
            const auto &at = plan.resolved_entry(w_idx);
            const bool by_location =
                at && kd_erase_at(key_dir_, key_span, *at, path(w_idx), follow);
            const auto existing =
                by_location ? std::optional{kd_hit(*at)}
                            : kd_erase(key_dir_, key_span, kd_ctx());
            if (existing) {
              const auto dec =
                  entry_size(key_span.size(), existing->value_size());
              file_stats_.patch(existing->file_id(), {.live_removed = dec});
            }
            removed_.add_key(key_span, next_seq_);
            const auto del_sz = entry_size(key_span.size(), 0);
            file_stats_.patch(active_file_id(), {.total_added = del_sz, .tombstone_added = del_sz});
            ++next_seq_;
            ++io_idx;
          } else {
            // RangeDel: iterate key_dir in [from, to), decrement live_bytes
            // on each affected file, erase from key_dir, then account for
            // the entry itself (a tombstone: total and tombstone bytes, never
            // live).
            const std::span<const std::byte> from_span{op.from};
            const std::span<const std::byte> to_span{op.to};

            // Collect keys to erase — cannot erase during iteration.
            std::vector<Key> to_erase;
            for (auto it = kd_lower_bound(key_dir_, from_span, kd_ctx());
                 it != std::default_sentinel; ++it) {
              auto [key_span, entry] = *it;
              if (Key{key_span} >= Key{to_span}) break;
              const auto dec =
                  entry_size(key_span.size(), entry.value_size());
              file_stats_.patch(entry.file_id(), {.live_removed = dec});
              to_erase.emplace_back(key_span);
            }
            for (const auto &k : to_erase) {
              const std::span<const std::byte> k_span{k};
              (void)kd_erase(key_dir_, k_span, kd_ctx());
            }
            removed_.add_range(from_span, to_span, next_seq_);

            const auto rd_sz = entry_size(op.from.size(), op.to.size());
            file_stats_.patch(active_file_id(), {.total_added = rd_sz, .tombstone_added = rd_sz});
            ++next_seq_;
            ++io_idx;
          }
        },
        plan.writes_[w_idx]);
  }

  // Account for BulkEnd marker.
  if (multi) {
    file_stats_.patch(active_file_id(),
                      {.total_added = kMarker, .marker_added = kMarker});
    ++next_seq_;
    ++io_idx;
  }

  file_stats_.patch(active_file_id(), {.min_sequence = batch_start_seq, .max_sequence = next_seq_ - 1});
  record_writes(plan);
  // A range delete changes keys RecentWrites cannot name.
  if (plan.has_range_delete()) raise_recent_floor();
}

auto TransientEngineState::can_apply_puts_checked(const WritePlan &plan)
    -> bool {
  if (!std::holds_alternative<WritePlan::SnapshotBase>(plan.base_.value) ||
      plan.writes_.empty() ||
      plan.resolved_.size() != plan.writes_.size())
    return false;
  return std::ranges::all_of(plan.writes_, [](const WritePlan::WriteOp &w) {
    return std::holds_alternative<WritePlan::PointPut>(w);
  });
}

auto TransientEngineState::apply_puts_checked(
    const WritePlan &plan, std::span<const std::uint64_t> offsets,
    std::vector<PutUndo> &undo) -> bool {
  PathFollow follow;
  // One per put applied, newest last. `key` points into the plan, which
  // outlives this call. Reserved up front, so a push never allocates after
  // the descent it records has changed the tree.
  undo.clear();
  undo.reserve(plan.writes_.size());

  const bool multi = plan.write_count() > 1;
  const auto first_seq = next_seq_;
  const std::size_t first_io = multi ? 1 : 0;
  std::size_t io_idx = first_io;
  if (multi) ++next_seq_;  // BulkBegin
  std::uint64_t put_bytes = 0;

  // Takes back every change the plan made, newest first, by location: no
  // record is read. The plan's pending records go too, up to and including
  // the put that failed, and its sequences are released.
  const auto abandon = [&]() -> bool {
    for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
      const bool undone =
          it->was ? kd_restore(key_dir_, it->key, it->now, *it->was)
                  : kd_remove(key_dir_, it->key, it->now);
      if (!undone)
        throw std::logic_error{"apply_puts_checked: undo found a key moved "
                               "from where the plan put it"};
    }
    // io_idx is the put that failed: its pending record was just noted.
    for (auto i = first_io; i <= io_idx; ++i)
      pending_.erase(pending_slot(active_file_id(), offsets[i]));
    next_seq_ = first_seq;
    return false;
  };

  for (std::size_t w_idx = 0; w_idx < plan.writes_.size(); ++w_idx) {
    const auto &op = std::get<WritePlan::PointPut>(plan.writes_[w_idx]);
    const std::span<const std::byte> key_span{op.key};
    const auto val_size = narrow<std::uint32_t>(op.value.size());
    note_pending(offsets[io_idx], next_seq_, key_span, val_size);
    const auto entry = KeyDirEntry::make(next_seq_, offsets[io_idx],
                                         active_file_id(), val_size);
    const auto *path = plan.path(w_idx);
    if (const auto &at = plan.resolved_entry(w_idx)) {
      if (!kd_put_at(key_dir_, key_span, *at, entry, path, follow))
        return abandon();
      undo.push_back({key_span, entry, kd_hit(*at)});
    } else {
      undo.push_back({key_span, entry,
                      kd_put(key_dir_, key_span, entry, kd_ctx(), path,
                             follow)});
      // An insert that displaced a record: the key appeared since the
      // snapshot. The record goes back with the rest of the plan.
      if (undo.back().was) return abandon();
    }
    put_bytes += entry_size(key_span.size(), val_size);
    ++next_seq_;
    ++io_idx;
  }
  if (multi) ++next_seq_;  // BulkEnd

  // Confirmed. The file stats land as apply_writes would leave them. They
  // are recorded only now: a recorded patch cannot be taken back, and
  // abandon() must leave none behind.
  const auto markers =
      multi ? 2 * marker_size(EntryType::BulkBegin) : std::uint64_t{0};
  file_stats_.patch(active_file_id(), {.live_added = put_bytes,
                                      .total_added = put_bytes + markers,
                                      .marker_added = markers,
                                      .min_sequence = first_seq,
                                      .max_sequence = next_seq_ - 1});
  for (const auto &u : undo) {
    if (u.was)
      file_stats_.patch(u.was->file_id(),
                        {.live_removed = entry_size(u.key.size(),
                                                    u.was->value_size())});
  }
  record_writes(plan);
  return true;
}

void TransientEngineState::apply_ingest(
    std::span<const DataEntryView> entries,
    std::span<const std::uint64_t> offsets) {
  assert(entries.size() == offsets.size());
  if (entries.empty()) return;

  const auto batch_start_seq = entries.front().sequence;
  std::uint64_t max_seq = 0;

  for (std::size_t i = 0; i < entries.size(); ++i) {
    const auto &e = entries[i];
    const auto offset = offsets[i];
    if (e.sequence > max_seq) max_seq = e.sequence;

    switch (e.entry_type) {
    case EntryType::BulkBegin:
    case EntryType::BulkEnd: {
      const auto m = marker_size(e.entry_type);
      file_stats_.patch(active_file_id(), {.total_added = m, .marker_added = m});
      break;
    }

    case EntryType::ChangeMarker: {
      // The source's promotion, stored as this node's: from here on the two
      // histories carry the same identity (#397).
      const auto m = change_marker_size(e.entry_type);
      file_stats_.patch(active_file_id(),
                        {.total_added = m, .change_marker_added = m});
      append_marker({e.sequence, decode_marker_id(e.value)});
      break;
    }

    case EntryType::Put: {
      const auto val_size = narrow<std::uint32_t>(e.value.size());
      note_pending(offset, e.sequence, e.key, val_size);
      const auto existing = kd_put(
          key_dir_, e.key,
          KeyDirEntry::make(e.sequence, offset, active_file_id(), val_size),
          kd_ctx());
      if (existing) {
        const auto dec =
            entry_size(e.key.size(), existing->value_size());
        file_stats_.patch(existing->file_id(), {.live_removed = dec});
      }
      const auto sz = entry_size(e.key.size(), val_size);
      file_stats_.patch(active_file_id(), {.live_added = sz, .total_added = sz});
      break;
    }

    case EntryType::Delete: {
      const auto existing = kd_erase(key_dir_, e.key, kd_ctx());
      if (existing) {
        const auto dec =
            entry_size(e.key.size(), existing->value_size());
        file_stats_.patch(existing->file_id(), {.live_removed = dec});
      }
      const auto del_sz = entry_size(e.key.size(), 0);
      file_stats_.patch(active_file_id(), {.total_added = del_sz, .tombstone_added = del_sz});
      break;
    }

    case EntryType::RangeDel: {
      // key = from, value = to
      std::vector<Key> to_erase;
      for (auto it = kd_lower_bound(key_dir_, e.key, kd_ctx());
           it != std::default_sentinel; ++it) {
        auto [key_span, entry] = *it;
        if (Key{key_span} >= Key{e.value}) break;
        const auto dec =
            entry_size(key_span.size(), entry.value_size());
        file_stats_.patch(entry.file_id(), {.live_removed = dec});
        to_erase.emplace_back(key_span);
      }
      for (const auto &k : to_erase) {
        (void)kd_erase(key_dir_, std::span<const std::byte>{k}, kd_ctx());
      }
      const auto rd_sz = entry_size(e.key.size(), e.value.size());
      file_stats_.patch(active_file_id(), {.total_added = rd_sz, .tombstone_added = rd_sz});
      break;
    }
    }
  }

  // Advance next_seq past the highest ingested sequence.
  if (max_seq >= next_seq_) next_seq_ = max_seq + 1;

  file_stats_.patch(active_file_id(), {.min_sequence = batch_start_seq, .max_sequence = max_seq});
}

void TransientEngineState::apply_seal_active_file(
    std::shared_ptr<DataFile> sealed_old) {
  // Every record placed in the sealed file was written before it was sealed
  // (a rotation follows a successful append), so the key directory reads it
  // from the file. Dropping them keeps the list in one file, where offsets
  // rise: the next file's id may be lower (PendingRecords).
  pending_.clear();
  files_.set(active_file_id(), std::move(sealed_old));
  active_file_id_.reset();
}

void TransientEngineState::apply_open_active_file(
    std::shared_ptr<DataFile> new_file) {
  assert(!has_active_file());
  const auto id = new_file->id();
  files_.set(id, std::move(new_file));
  file_stats_.set(id, FileStats{});
  active_file_id_ = id;
}

auto TransientEngineState::apply_vacuum_move(
    const VacuumRemap &remap, std::span<const VacuumMapping> keys)
    -> std::size_t {
  const auto source_id = remap.source->id();
  const auto copy_id = remap.copy->id();
  // Registering the copy again would forget what is live in it.
  if (!files_.contains(source_id))
    throw std::logic_error{"apply_vacuum_move: the source is already dropped"};
  if (!vacuum_copy_) {
    const auto &scan = remap.scan;
    const auto copy_floor = remap.copy->vacuum_floor();
    files_.set(copy_id, remap.copy);
    file_stats_.set(copy_id,
                    FileStats{0, scan.total_bytes, scan.min_sequence,
                              scan.max_sequence, scan.tombstone_bytes,
                              scan.marker_bytes, scan.change_marker_bytes,
                              copy_floor});
    max_vacuum_floor_ = std::max(max_vacuum_floor_, copy_floor);
    vacuum_copy_ = VacuumCopy{copy_id};
  }

  std::size_t moved = 0;
  std::uint64_t bytes = 0;
  for (const auto &m : keys) {
    if (!kd_put_at(key_dir_, m.key,
                   KeyDirEntry::make(m.sequence, m.old_offset, source_id,
                                     m.value_size),
                   KeyDirEntry::make(m.sequence, m.new_offset, copy_id,
                                     m.value_size)))
      continue;
    ++moved;
    bytes += entry_size(m.key.size(), m.value_size);
  }
  file_stats_.patch(source_id, {.live_removed = bytes});
  file_stats_.patch(copy_id, {.live_added = bytes});
  vacuum_copy_->keys_moved += moved;
  return moved;
}

auto TransientEngineState::apply_vacuum_finish(const VacuumRemap &remap)
    -> bool {
  // Registers the copy if no step has: it may hold nothing live.
  (void)apply_vacuum_move(remap, {});
  const auto source_id = remap.source->id();
  if (file_stats_.get(source_id)->live_bytes != 0) return false;
  apply_remove_file(source_id);
  vacuum_copy_.reset();
  return true;
}

void TransientEngineState::apply_remove_file(std::uint32_t file_id) {
  if (file_stats_.get(file_id)->live_bytes != 0)
    throw std::logic_error{"apply_remove_file: the file holds live entries"};
  files_.erase(file_id);
  file_stats_.erase(file_id);
}

void TransientEngineState::apply_install_floor_file(
    std::shared_ptr<DataFile> floor_file) {
  const auto id = floor_file->id();
  const auto floor = floor_file->vacuum_floor();
  files_.set(id, std::move(floor_file));
  FileStats fs{};
  fs.vacuum_floor = floor;
  file_stats_.set(id, fs);
  max_vacuum_floor_ = std::max(max_vacuum_floor_, floor);
}

void TransientEngineState::apply_resume(
    std::uint32_t file_id, const std::vector<ResumeEntry> &entries,
    std::uint64_t valid_offset) {
  std::uint64_t max_seq = 0;
  std::uint64_t seq_min = 0;
  std::uint64_t seq_max = 0;
  std::uint64_t tomb = 0;
  std::uint64_t mark = 0;
  std::uint64_t cm = 0;
  for (const auto &e : entries) {
    const std::span<const std::byte> key_span{e.key};
    if (e.sequence > max_seq) max_seq = e.sequence;
    if (seq_min == 0) seq_min = e.sequence;  // entries are in file order
    if (e.sequence > seq_max) seq_max = e.sequence;
    // entries holds every committed entry in the file, so the file's
    // tombstones are rebuilt from scratch here, like its bounds.
    tomb += tombstone_size(e.entry_type, e.key.size(), e.range_end.size());
    mark += marker_size(e.entry_type);
    cm += change_marker_size(e.entry_type);

    switch (e.entry_type) {
    case EntryType::Put: {
      const auto existing = kd_get(key_dir_, key_span, kd_ctx());
      if (!existing || existing->sequence() < e.sequence) {
        if (existing) {
          const auto dec = entry_size(key_span.size(), existing->value_size());
          file_stats_.patch(existing->file_id(), {.live_removed = dec});
        }
        const auto inc = entry_size(key_span.size(), e.value_size);
        file_stats_.patch(file_id, {.live_added = inc});
        (void)kd_put(key_dir_, key_span,
                     KeyDirEntry::make(e.sequence, e.file_offset, file_id,
                                       e.value_size),
                     kd_ctx());
      }
      break;
    }
    case EntryType::Delete: {
      const auto existing = kd_get(key_dir_, key_span, kd_ctx());
      if (existing && existing->sequence() < e.sequence) {
        const auto dec = entry_size(key_span.size(), existing->value_size());
        file_stats_.patch(existing->file_id(), {.live_removed = dec});
        (void)kd_erase(key_dir_, key_span, kd_ctx());
      }
      break;
    }
    case EntryType::RangeDel: {
      // Same suppression rule recovery applies when it replays a range
      // tombstone from a hint file: erase every key in [from, to) carrying a
      // lower sequence. Skipping it here would leave the resumed key
      // directory holding keys a fresh open would not — the one divergence
      // resume() exists to prevent.
      const Key end{std::span<const std::byte>{e.range_end}};
      std::vector<Key> to_erase;
      for (auto it = kd_lower_bound(key_dir_, key_span, kd_ctx());
           it != std::default_sentinel; ++it) {
        auto [k, entry] = *it;
        if (Key{k} >= end) break;
        if (entry.sequence() >= e.sequence) continue;
        const auto dec = entry_size(k.size(), entry.value_size());
        file_stats_.patch(entry.file_id(), {.live_removed = dec});
        to_erase.emplace_back(k);
      }
      for (const auto &k : to_erase)
        (void)kd_erase(key_dir_, std::span<const std::byte>{k}, kd_ctx());
      break;
    }
    case EntryType::ChangeMarker:
      // A promotion whose marker reached the file but was never published —
      // set_mode(Leader) failed after its append — is in the list from here.
      // One already published is in it already, so only a marker above the
      // list's last is added.
      // The list is never empty when it exists.
      if (const auto *ms = change_markers_.get();
          !ms || ms->back().since_sequence < e.sequence) {
        append_marker({e.sequence, e.marker_id});
      }
      break;
    case EntryType::BulkBegin:
    case EntryType::BulkEnd:
      // A marker carries no key and no value, so it moves no key directory
      // entry and no live byte. Its sequence is counted above with every
      // other entry's, which is the whole reason the scan collects it: the
      // file's bounds must describe the sequences the file actually holds.
      // An orphaned pair never reaches here — it lies above valid_offset and
      // is truncated rather than replayed.
      break;
    }
  }

  if (max_seq >= next_seq_) {
    next_seq_ = max_seq + 1;
  }

  // apply_resume owns the truncated file's stats, so callers need no
  // mutable file_stats access. Its live bytes moved entry by entry above;
  // its extent, bounds and tombstones are rebuilt from the entries.
  if (auto fs = file_stats_.get(file_id)) {
    fs->total_bytes = valid_offset > kDataFileHeaderSize
                          ? valid_offset - kDataFileHeaderSize
                          : 0;
    fs->min_sequence = seq_min;
    fs->max_sequence = seq_max;
    fs->tombstone_bytes = tomb;
    fs->marker_bytes = mark;
    fs->change_marker_bytes = cm;
    file_stats_.set(file_id, *fs);
  }
}

auto TransientEngineState::active_file() -> WritableDataFile & {
  return static_cast<WritableDataFile &>(**files_.get(active_file_id()));
}

auto TransientEngineState::active_file_ptr() const -> std::shared_ptr<DataFile> {
  return *files_.get(active_file_id());
}

auto TransientEngineState::is_rotation_needed(std::uint64_t threshold) const
    -> bool {
  const auto sz = (*files_.get(active_file_id()))->size();
  const auto entry_bytes =
      sz > kDataFileHeaderSize ? sz - kDataFileHeaderSize : 0;
  const auto limit =
      std::min<std::uint64_t>(threshold, kMaxFileBytes - kDataFileHeaderSize);
  return entry_bytes >= limit;
}

auto TransientEngineState::next_seq() const noexcept -> std::uint64_t {
  return next_seq_;
}

void TransientEngineState::apply_sync(std::uint64_t batch_max_seq) {
  if (batch_max_seq > durable_seq_) {
    durable_seq_ = batch_max_seq;
  }
}

auto TransientEngineState::durable_seq() const noexcept -> std::uint64_t {
  return durable_seq_;
}

void TransientEngineState::note_sync_requested(std::uint64_t seq) {
  sync_requested_seq_ = std::max(sync_requested_seq_, seq);
}

auto TransientEngineState::persistent() && -> std::shared_ptr<EngineState> {
  auto s = std::make_shared<EngineState>(scratch_bytes_);
  s->key_dir = std::move(key_dir_).persistent();
  s->files = std::move(files_).persistent();
  s->file_stats = std::move(file_stats_).persistent();
  s->active_file_id = active_file_id_;
  s->next_seq = next_seq_;
  s->durable_seq = durable_seq_;
  s->sync_requested_seq = sync_requested_seq_;
  s->max_vacuum_floor = max_vacuum_floor_;
  s->mode = mode_;
  s->degraded = degraded_;
  s->degraded_reason = std::move(degraded_reason_);
  s->change_markers = std::move(change_markers_);
  s->recent_writes = std::move(recent_writes_);
  s->vacuum_copy = vacuum_copy_;
  return s;
}

} // namespace bytecask

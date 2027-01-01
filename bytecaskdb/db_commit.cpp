// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — the commit path: writer executors, pipeline stage 2, durability waits

module;
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

module bytecask;

namespace bytecask {

// Prepares and applies one slot against the transient. Appends nothing: its
// only I/O is the record reads a key directory that holds no key bytes needs
// to place keys and check guards. A slot that succeeds leaves its entries in
// scratch.entries, the group's list; every buffer it uses is scratch's.
// running_offset is advanced by the total byte size of entries produced.
// Returns false on validation failure (slot.result set to the refusal).
// durable is left false on success; execute_slots fills it in once the
// batch's durability is known.
auto DB::execute_slot(TransientEngineState &t, EngineSlot &slot,
                      CommitScratch &scratch, std::uint64_t &running_offset,
                      bool can_rotate) -> bool {
  auto &all_entries = scratch.entries;
  if (slot.plan.empty()) {
    slot.result = CommitResult{};
    return true;
  }

  std::uint64_t rests_on = 0;
  using Verdict = TransientEngineState::Verdict;
  // A plan that does not hold leaves the slot refused.
  const auto refuse = [&](Verdict verdict) {
    if (verdict == Verdict::TooOld) {
      // Nothing the head holds decides it, so there is nothing to wait for.
      slot.result = std::unexpected{PlanRefusal::TooOld};
      return false;
    }
    slot.rests_on = rests_on;
    slot.result = std::unexpected{PlanRefusal::Conflict};
    return false;
  };
  // A plan of snapshot puts is checked by the descents that apply it; any
  // other plan is checked in a pass of its own first.
  auto checked = TransientEngineState::can_apply_puts_checked(slot.plan);
#ifdef BYTECASK_TESTING
  checked = checked && !test_two_pass_;
#endif
  // The answer prepared before the section stands if nothing it read was
  // written since; otherwise the plan is validated here, as before.
  const auto prepared =
      recent_writes_->verify(slot.plan.checks_, checked, t.next_seq() - 1,
                             head_generation_.load()) ==
      RecentWrites::Verdict::kUnchanged;
  (prepared ? counters_.validations_prepared
            : counters_.validations_in_section)
      .fetch_add(1, std::memory_order_relaxed);
#ifdef BYTECASK_TESTING
  if (prepared) {
    std::uint64_t ignored = 0;
    // TooOld is no disagreement: the log may have dropped, since, a delete it
    // still held when the answer was prepared.
    if (t.validate_preconditions(slot.plan, deletes_, ignored, checked) ==
        Verdict::Conflict)
      test_prepared_disagreements_.fetch_add(1, std::memory_order_relaxed);
  }
#endif
  if (!prepared) {
    const auto verdict =
        t.validate_preconditions(slot.plan, deletes_, rests_on, checked);
    if (verdict != Verdict::Holds) return refuse(verdict);
  }

  // The slot's entries go straight into the group's list, and leave it
  // again unless the slot is applied: a slot that fails writes nothing.
  struct SlotEntries {
    std::vector<DataEntryView> &list;
    std::size_t first;
    bool applied{false};
    ~SlotEntries() {
      if (!applied)
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(first),
                   list.end());
    }
  } slot_entries{all_entries, all_entries.size()};
  t.prepare_write(slot.plan, all_entries);
  const auto entries = std::span{all_entries}.subspan(slot_entries.first);
  if (entries.empty()) {
    slot.rests_on = rests_on;
    slot.result = CommitResult{};
    return true;
  }

  // Both refusals come before apply_writes touches the transient, so the
  // slot fails alone and the rest of the group commits.
  if (entries.back().sequence > KeyDirEntry::kMaxSequence) {
    slot.err = std::make_exception_ptr(std::runtime_error{std::format(
        "sequence space exhausted: the write needs sequences up to {}, "
        "above the limit of {}",
        entries.back().sequence, KeyDirEntry::kMaxSequence)});
    return false;
  }
  const auto entry_limit = std::min<std::uint64_t>(
      rotation_threshold_, kMaxFileBytes - kDataFileHeaderSize);
  if (!can_rotate &&
      (running_offset > kDataFileHeaderSize
           ? running_offset - kDataFileHeaderSize
           : 0) +
              slot.plan.write_bytes() >=
          entry_limit) {
    slot.err = std::make_exception_ptr(file_ids_exhausted());
    return false;
  }

  // Pre-compute offsets from running_offset (tracks the file position
  // across all slots in the group, without actual I/O). It advances only
  // once the plan is applied: a plan that conflicts writes nothing.
  auto &offsets = scratch.offsets;
  offsets.resize(entries.size());
  auto next_offset = running_offset;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    offsets[i] = next_offset;
    next_offset += entry_size(entries[i].key.size(), entries[i].value.size());
  }

  // Paths found in a head the engine has since gone back from name leaves
  // of a tree this transient does not descend from: the plan drops them
  // and goes by key.
  if (slot.plan.paths_generation_ != head_generation_.load()) {
    if (!slot.plan.paths_.empty()) {
      counters_.write_paths_stale.fetch_add(1, std::memory_order_relaxed);
      slot.plan.paths_.clear();
    }
  }
  if (!checked ||
      !t.apply_puts_checked(slot.plan, offsets, scratch.undo)) {
    // A put the descents could not confirm leaves the plan unapplied: check
    // it in a pass of its own, which settles a real conflict and its
    // rests_on exactly as before, then apply it.
    if (checked) {
      counters_.write_check_fallbacks.fetch_add(1, std::memory_order_relaxed);
      const auto verdict =
          t.validate_preconditions(slot.plan, deletes_, rests_on);
      if (verdict != Verdict::Holds) return refuse(verdict);
    }
    t.apply_writes(slot.plan, offsets);
  }
  running_offset = next_offset;
  slot_entries.applied = true;

  slot.result = CommitResult{.sequence = entries.back().sequence};
  return true;
}

void DB::CommitScratch::reset(std::size_t limit_bytes) noexcept {
  const auto release = [limit_bytes]<typename Buf>(Buf &buf) noexcept {
    buf.clear();
    if (buf.capacity() * sizeof(typename Buf::value_type) > limit_bytes)
      buf = Buf{};
  };
  release(entries);
  release(offsets);
  release(io_offsets);
  release(pending);
  release(undo);
}

// Executor callback shared by solo_writer_ and write_group_ — stage 1 of
// the commit pipeline: (1) per-slot validate/prepare/apply in-memory,
// collecting entries; (2) one append_entries call for all collected
// entries; then the resulting state becomes the prepared head. No fdatasync
// and no publication here — commit_wait does both, so this batch's phase 1
// and 2 overlap the previous batch's fdatasync. The one exception is a
// batch that crosses the rotation threshold: it quiesces the pipeline and
// runs sync / rotate / publish inline, once per max_file_bytes.
void DB::execute_slots(std::vector<Slot *> &batch) {
  std::lock_guard<std::mutex> wg{*write_mu_};
  // Destroyed before the lock is released, after every group: the slots'
  // writers may free their plans as soon as the batch returns.
  struct ScratchReset {
    CommitScratch &scratch;
    std::size_t limit;
    ~ScratchReset() { scratch.reset(limit); }
  } scratch_reset{commit_scratch_, scratch_bytes_};
  // Declared after the lock, so it measures only the time the lock is held.
  struct BusyTimer {
    std::atomic<std::int64_t> &total;
    std::chrono::steady_clock::time_point start{std::chrono::steady_clock::now()};
    ~BusyTimer() {
      total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now() - start)
                          .count(),
                      std::memory_order_relaxed);
    }
  } busy{counters_.group_writer_busy_ns};

  counters_.group_writer_batches.fetch_add(1, std::memory_order_relaxed);
  counters_.group_writer_coalesced.fetch_add(
      static_cast<std::int64_t>(batch.size()), std::memory_order_relaxed);

  // Every group starts below max_file_bytes (a group that reaches it
  // rotates), and its first slot holds at most kMaxBatchBytes, so that slot
  // ends inside the 32-bit packed offset. A later slot that would end past
  // it starts the next group, after the rotation. At the default
  // max_file_bytes a group would need gigabytes of writes to split.
  std::span<Slot *> rest{batch};
  while (!rest.empty()) rest = rest.subspan(execute_group(rest));
}

auto DB::execute_group(std::span<Slot *> batch) -> std::size_t {
  // Admission is decided on the published state, not the head: a flush
  // fails without write_mu_ and head_ is only reset by the next barrier,
  // so the head can be non-degraded while the engine is. (Mode is the same
  // in both — set_mode is a barrier.) A batch that loaded head_ just before
  // such a failure still ends in commit_wait with the flush error, its
  // bytes handled by resume() like the failed flush's.
  auto published = load_state();
  if (const auto ex = write_refusal(*published)) {
    for (auto *s : batch) s->err = ex;
    return batch.size();
  }
  // The first write since the open or a resume(): the group is applied and
  // appended like any other once there is a file for it, behind the marker
  // that starts this run's history. The marker is the group's own entry, so
  // that it is published by the flush that makes it durable or acknowledges
  // a write with it, and never ahead of one. Until the append, which answers
  // for its own failures, one refuses writes: the next group would take the
  // marker for written.
  struct OwedMarker {
    DB &db;
    bool owed{false};
    ~OwedMarker() {
      if (owed) db.refuse_writes();
    }
  } marker{*this};
  if (!published->active_file_id) {
    try {
      const auto role = quiesce();
      open_active_file();
    } catch (...) {
      const auto ex = std::current_exception();
      for (auto *s : batch) s->err = ex;
      return batch.size();
    }
    published = load_state();
    // Past the last packable sequence a leader can write nothing, so there
    // is no history to start.
    marker.owed = published->next_seq <= KeyDirEntry::kMaxSequence;
  }
  auto current = load_head();

  auto t = current->transient();
  // The transient notes its pending records in the scratch list's capacity,
  // and gives it back however the group ends. The records borrow the
  // slots' keys, so the list is emptied before the slots are released.
  t.pending_.swap(commit_scratch_.pending);
  struct PendingBack {
    PendingRecords &transient;
    PendingRecords &scratch;
    ~PendingBack() {
      scratch.swap(transient);
      scratch.clear();
    }
  } pending_back{t.pending_, commit_scratch_.pending};
  auto &file = t.active_file();
  auto initial_offset = static_cast<std::uint64_t>(file.size());
  auto running_offset = initial_offset;
  auto &all_entries = commit_scratch_.entries;
  all_entries.clear();
  auto any_sync = false;
  std::array<std::byte, kChangeMarkerIdBytes> marker_id{};
  if (marker.owed) {
    const auto id = random_marker_id();
    marker_id = encode_marker_id(id);
    all_entries.push_back(
        {t.next_seq(), EntryType::ChangeMarker, {}, marker_id});
    running_offset += change_marker_size(EntryType::ChangeMarker);
    t.apply_change_marker(t.next_seq(), id);
  }
  // Without an id for the next file the active file cannot be rotated, so a
  // write that would take it to the threshold is refused before any I/O.
  const auto can_rotate = file_ids_left() > 0;

  // Phase 1: pure in-memory — validate, prepare, pre-compute offsets,
  // apply_writes for each slot sequentially, up to the slot that reaches
  // the rotation threshold.
  // The group ends before a slot that would take the file past the 32-bit
  // packed offset; the first slot always fits (see execute_slots).
  std::size_t taken = 0;
  for (; taken < batch.size(); ++taken) {
    auto &slot = static_cast<EngineSlot &>(*batch[taken]);
    if (taken > 0 &&
        running_offset + slot.plan.write_bytes() > max_group_file_bytes()) {
      break;
    }
    slot.sync = slot.opts.sync;
    execute_slot(t, slot, commit_scratch_, running_offset, can_rotate);
    any_sync |= slot.opts.sync;
  }
  batch = batch.first(taken);
  // Nobody acknowledges a marker that no write follows, so it is made
  // durable before it is published.
  const auto marker_alone = marker.owed && all_entries.size() == 1;
  any_sync |= marker_alone;
  const auto paths = kd_path_stats(t.key_dir_);
  counters_.write_paths_replayed.fetch_add(
      static_cast<std::int64_t>(paths.replayed), std::memory_order_relaxed);
  counters_.write_paths_missed.fetch_add(
      static_cast<std::int64_t>(paths.missed), std::memory_order_relaxed);

  // A sync slot that appended nothing (an empty, guard-only or no-op plan)
  // still makes the promise every sync=true write makes: on return, every
  // write before it is durable. It waits for the head's last sequence, which
  // is how a caller that writes with sync=false bounds what a crash can lose.
  const auto head_last_seq = t.next_seq() > 0 ? t.next_seq() - 1 : 0;
  auto sync_only_pending = false;
  for (auto *s : batch) {
    auto &slot = static_cast<EngineSlot &>(*s);
    if (slot.opts.sync && slot.result && slot.result->sequence == 0 &&
        head_last_seq > published->durable_seq) {
      slot.sync_through = head_last_seq;
      sync_only_pending = true;
    }
  }

  if (all_entries.empty()) {
    // No entry was appended by any slot: every result is {sequence = 0}.
    // durable is true once nothing earlier is unsynced — at once, or after
    // the flush this head now asks for (commit_wait).
    for (auto *s : batch) {
      auto &slot = static_cast<EngineSlot &>(*s);
      if (slot.result) slot.result->durable = slot.sync_through == 0;
    }
    if (sync_only_pending) {
      t.note_sync_requested(head_last_seq);
      advance_head(std::move(t).persistent());
    }
    return batch.size();
  }

  // Highest sequence in this batch — the fdatasync that covers it advances
  // durable_seq to it.
  const auto batch_max_seq = t.next_seq() - 1;

  // Phase 2: one I/O call for all collected entries.
  auto &io_offsets = commit_scratch_.io_offsets;
  io_offsets.resize(all_entries.size());
  marker.owed = false;
  try {
    file.append_entries(all_entries, io_offsets, scratch_bytes_);
  } catch (...) {
    auto ex = std::current_exception();
    // No fdatasync here. One that fails takes the error with it: Linux marks
    // the pages it covered clean without writing them and reports that to
    // this call alone, so the next flush, which syncs a waiting sync=true
    // write, would succeed over pages the device never got and report that
    // write durable (#955). resume() rewrites the file durably anyway.
    counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
    // An append that failed partway leaves the chunks it wrote in the file,
    // unpublished: the next write must not be appended after them.
    // Publishing needs the flush role: an in-flight flush must land (or
    // fail) first, so its publication cannot overwrite the degraded state.
    // A quiesce() that throws has refused writes itself (flush_threw).
    degrade([&] {
      const auto role = quiesce();
      store_state(load_state()->degraded_copy(std::format(
          "append IO error on '{}': call resume() to recover.",
          file.path().string())));
    });
    for (auto *s : batch) {
      if (!s->err) s->err = ex;
    }
    return batch.size();
  }
  // The group's removals are in the file: from here it is published, or the
  // engine refuses writes until resume(). Before the append, a failure drops
  // the transient and the removals with it; its sequences, if resume()
  // replays them, are a gap the log never recorded.
  deletes_.record(t.staged_removals(), current->next_seq, batch_max_seq);

  try {
#ifdef BYTECASK_TESTING
    if (test_after_append_) test_after_append_();
#endif
    commit_appended(t, std::move(published), batch, any_sync, batch_max_seq,
                    running_offset - initial_offset);
    if (marker_alone) {
      // No slot appended anything, so none would wait for this flush.
      const auto role = quiesce();
      if (refused(*load_state())) fail_with_flush_error(batch);
    }
  } catch (...) {
    // The batch is in the file and nothing published it: what the engine
    // holds no longer matches the file, so writes after it would build on
    // a wrong state. Refused until resume(), which replays the batch.
    const auto ex = std::current_exception();
    for (auto *s : batch) {
      if (!s->err) s->err = ex;
    }
    refuse_writes();
  }
  return batch.size();
}

// Everything after a group's entries reach the file: publishing the head,
// or the rotation barrier and the publication after it. Throws only for a
// failure no handler here degrades for, which execute_group turns into a
// refusal: the entries are in the file either way.
void DB::commit_appended(TransientEngineState &t,
                         std::shared_ptr<const EngineState> published,
                         std::span<Slot *> batch, bool any_sync,
                         std::uint64_t batch_max_seq,
                         std::uint64_t appended_bytes) {
  auto &file = t.active_file();
  counters_.bytes_written.fetch_add(static_cast<std::int64_t>(appended_bytes),
                                    std::memory_order_relaxed);
  if (any_sync) t.note_sync_requested(batch_max_seq);

  if (!t.is_rotation_needed(rotation_threshold_)) {
    assert(t.active_file().size() <=
           kDataFileHeaderSize +
               std::min<std::uint64_t>(rotation_threshold_,
                                       kMaxFileBytes - kDataFileHeaderSize));
    advance_head(std::move(t).persistent());
    // durable is filled in by commit_wait once the flush covering this
    // batch has landed.
    return;
  }

  // Rotation barrier: everything before this batch is flushed and
  // published, and this thread holds the flush role until `role` dies.
  // Two fdatasyncs, once per max_file_bytes: quiesce() flushes the previous
  // head, then this batch is synced before the file is sealed. apply_sync
  // gives t the durable_seq the head chain does not carry; degraded
  // transitions build on the published state.
  auto role = quiesce();
  published = load_state();  // quiesce may have published the previous head
  // The flush quiesce() waited on — this thread's or another writer's — may
  // have failed. t is built on a head the engine has already given up on,
  // so publishing it would clear the degrade without resume() and leave
  // flush_error_ set under a healthy-looking state. The batch fails with
  // that flush's error, like every other write appended behind it; resume()
  // recovers its bytes with theirs.
  if (refused(*published)) {
    fail_with_flush_error(batch);
    return;
  }
  try {
    file.sync();
    counters_.fsyncs.fetch_add(1, std::memory_order_relaxed);
    t.apply_sync(batch_max_seq);
  } catch (...) {
    auto ex = std::current_exception();
    counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
    degrade_from(published, [&] {
      return std::format(
          "rotation fdatasync failed on '{}': bytes in page cache but "
          "durability not confirmed. Call resume() to recover.",
          file.path().string());
    });
    for (auto *s : batch) {
      if (!s->err) s->err = ex;
    }
    return;
  }
  PreparedRotation rotation;
  try {
    rotation = prepare_rotation(t);
  } catch (...) {
    auto ex = std::current_exception();
    counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
    degrade_transient(t, published, [&] {
      return std::format(
          "post-write rotation failed for '{}': active file is sealed "
          "but new file could not be created. Call resume() to recover.",
          file.path().string());
    });
    for (auto *s : batch) {
      if (!s->err) s->err = ex;
    }
    return;
  }
  finish_rotation(t, std::move(rotation));
  counters_.file_rotations.fetch_add(1, std::memory_order_relaxed);
  counters_.files_opened.fetch_add(1, std::memory_order_relaxed);

  if (any_sync) {
    try {
      file.sync();
      counters_.fsyncs.fetch_add(1, std::memory_order_relaxed);
      t.apply_sync(batch_max_seq);
    } catch (...) {
      auto ex = std::current_exception();
      counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
      degrade_from(published, [&] {
        return std::format(
            "commit fdatasync failed on '{}': bytes in page cache but "
            "durability not confirmed. Call resume() to recover.",
            file.path().string());
      });
      for (auto *s : batch) {
        if (!s->err) s->err = ex;
      }
      return;
    }
  }

  assert(t.active_file().size() <=
         kDataFileHeaderSize +
             std::min<std::uint64_t>(rotation_threshold_,
                                     kMaxFileBytes - kDataFileHeaderSize));
  const auto final_durable_seq = t.durable_seq();
  store_state(published, std::move(t).persistent());
  prune_committed_files(*load_state());
  for (auto *s : batch) {
    auto &slot = static_cast<EngineSlot &>(*s);
    if (slot.result) slot.result->durable = final_durable_seq >= slot.result->sequence;
  }
}

void DB::fail_with_flush_error(std::span<Slot *> batch) {
  std::exception_ptr ex;
  {
    std::lock_guard<std::mutex> lk{durable_mu_};
    ex = flush_error_;
  }
  if (!ex) ex = std::make_exception_ptr(DbDegraded{degraded_reason()});
  for (auto *s : batch) {
    if (!s->err) s->err = ex;
  }
}

void DB::flush_pending() {
  auto head = load_head();
  auto published = load_state();
  if (refused(*published)) return;
  const bool need_sync = head->sync_requested_seq > published->durable_seq;
  // Nothing appended and no sync asked for. A sync-only write appends
  // nothing but asks for one: the entries it covers may all be published
  // already, by flushes that did not sync them. Keys vacuum moved have no
  // sequence either, and a barrier would drop a head left unpublished.
  if (head->next_seq <= published->next_seq && !need_sync &&
      head->vacuum_copy == published->vacuum_copy)
    return;

  if (need_sync) {
#ifdef BYTECASK_TESTING
    if (test_before_flush_sync_) test_before_flush_sync_();
#endif
    commit_delay_.on_sync_start();
    const auto sync_start = std::chrono::steady_clock::now();
    try {
      static_cast<WritableDataFile &>(head->active_file()).sync();
      counters_.fsyncs.fetch_add(1, std::memory_order_relaxed);
    } catch (...) {
      flush_failed(std::current_exception(), published,
                   head->active_file().path());
      return;
    }
    commit_delay_.on_sync_end(std::chrono::steady_clock::now() - sync_start);
  }

#ifdef BYTECASK_TESTING
  if (test_before_publish_) test_before_publish_();
#endif
  // Publish the head as it stood before the fdatasync. Entries appended
  // since are not claimed: the next flush covers them. O(1): persistent
  // roots are shared, only the integers differ. durable_seq is assigned
  // here; the head's own value is whatever state it was derived from.
  auto pub = std::make_shared<EngineState>(*head);
  pub->durable_seq = need_sync ? head->next_seq - 1 : published->durable_seq;
  store_state(published, std::move(pub));
}

void DB::flush_failed(std::exception_ptr ex,
                      const std::shared_ptr<const EngineState> &published,
                      const std::filesystem::path &active_path) {
  counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
  // Recorded before writes are refused: a waiter that sees the refusal
  // re-checks flush_error_ under durable_mu_ (commit_wait), so none reports
  // DbDegraded where the contract promises the I/O error.
  {
    std::lock_guard<std::mutex> lk{durable_mu_};
    flush_error_ = std::move(ex);
  }
  degrade_from(published, [&] {
    return std::format(
        "commit fdatasync failed on '{}': bytes in page cache but "
        "durability not confirmed. Call resume() to recover.",
        active_path.string());
  });
}

void DB::finish_flush() {
  flush_in_flight_.store(false, std::memory_order_release);
  { std::lock_guard<std::mutex> lk{durable_mu_}; }
  durable_cv_.notify_all();
}

void DB::flush_once() {
  // Let slots already inside the write group finish stage 1 so this flush
  // covers them. Writers released by the previous flush re-enter within a
  // few microseconds but need a stage-1 batch (validate, apply, pwritev)
  // before they are in the head; a flush that starts the instant the role
  // is won leaves them for the flush after. Measured with 8 zero-think-time
  // writers: 4.15 → 7.78 commits per fdatasync, +64% throughput, same
  // fdatasync rate. A throughput heuristic only, which is why it lives
  // here and not in flush_pending: quiesce() callers hold write_mu_, so a
  // running leader would be blocked on it and busy() could never clear.
  // Bounded so a stalled leader cannot hold the disk; the bound only binds
  // under continuous arrivals, where it is ~8% of a flush.
  //
  // Only a flush that will fdatasync settles: one the head already owes, or
  // one a synced writer still in stage 1 will need. An unsynced flush has
  // no fdatasync to share, and settling would only delay its publication —
  // under continuous unsynced writers, by the whole bound on every flush
  // (docs/write_path_investigation.md: +19% oltp_write_only without it).
  {
    const auto owes_sync = [&] {
      return write_group_.sync_busy() ||
             load_head()->sync_requested_seq > load_state()->durable_seq;
    };
    if (owes_sync()) commit_delay_.wait();
    const auto deadline =
        std::chrono::steady_clock::now() + kFlushSettleMax;
    bool settled = false;
    while (write_group_.busy() && owes_sync()
           && std::chrono::steady_clock::now() < deadline) {
      settled = true;
      std::this_thread::yield();
    }
    if (settled) counters_.flush_settles.fetch_add(1, std::memory_order_relaxed);
  }
  try {
    flush_pending();
  } catch (...) {
    flush_threw();
  }
  finish_flush();
}

void DB::flush_threw() noexcept {
  // The head's entries are in the file and the flush that should have
  // published them did not: writes are refused, and every writer waiting
  // on this flush gets its error, as after a failed fdatasync.
  {
    std::lock_guard<std::mutex> lk{durable_mu_};
    flush_error_ = std::current_exception();
  }
  refuse_writes();
}

auto DB::refused(const EngineState &s) const noexcept -> bool {
  return s.degraded || write_fault_.load(std::memory_order_acquire);
}

void DB::refuse_writes() noexcept {
  write_fault_.store(true, std::memory_order_release);
  try {
#ifdef BYTECASK_TESTING
    if (test_before_refusal_publish_) test_before_refusal_publish_();
#endif
    publish_degraded_if_healthy(kWriteFaultReason);
  } catch (...) {
    // No memory to publish it: write_fault_ alone refuses until resume().
  }
  { std::lock_guard<std::mutex> lk{durable_mu_}; }
  durable_cv_.notify_all();
}

auto DB::quiesce() -> FlushRole {
  for (;;) {
    if (!flush_in_flight_.exchange(true, std::memory_order_acq_rel)) {
      try {
        flush_pending();
      } catch (...) {
        flush_threw();
        finish_flush();
        throw;
      }
      return FlushRole{*this};
    }
    std::unique_lock<std::mutex> lk{durable_mu_};
    durable_cv_.wait(lk, [&] {
      return !flush_in_flight_.load(std::memory_order_acquire);
    });
  }
}

void DB::commit_wait(EngineSlot &slot) {
  auto &result = *slot.result;
  const auto target =
      result.sequence != 0 ? result.sequence : slot.sync_through;
  const bool want_durable = slot.opts.sync;
  for (;;) {
    auto published = load_state();
    const bool covered = want_durable
        ? published->durable_seq >= target
        : published->next_seq > target;
    if (covered) {
      result.durable = published->durable_seq >= target;
      // Another thread may still be inside the publication that covers this
      // write. Reads that start after this return reload all the same: this
      // thread saw the state, so it happens-after the publisher raised
      // publishing_ (see the raw store_state).
      return;
    }
    // Read before flush_error_: a failed flush records its error before it
    // refuses writes (flush_failed, flush_threw), so a refusal seen here
    // finds the error below, and the I/O error is reported, not DbDegraded.
    const bool refusing = refused(*published);
    {
      std::lock_guard<std::mutex> lk{durable_mu_};
      if (flush_error_) std::rethrow_exception(flush_error_);
    }
    if (refusing) throw DbDegraded{degraded_reason()};

    if (!flush_in_flight_.exchange(true, std::memory_order_acq_rel)) {
      flush_once();
      continue;
    }
    counters_.commit_wait_blocked.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock<std::mutex> lk{durable_mu_};
    // Woken by finish_flush (role released, error recorded) and by
    // store_state when durable_seq advances. The coverage term is for a
    // waiter that loaded `published` before a flush landed and reached the
    // wait after: it must not sleep until the flush after that one.
    durable_cv_.wait(lk, [&] {
      if (!flush_in_flight_.load(std::memory_order_acquire)) return true;
      if (flush_error_ != nullptr) return true;
      auto now = load_state();
      return want_durable ? now->durable_seq >= target
                          : now->next_seq > target;
    });
  }
}

// Plans are validated against the head, which is right — two in-flight
// writes to one key must not both pass — but the head holds writes not yet
// published, and one of them may yet fail. A slot that appended something
// waits for its own publication in commit_wait, which covers every entry
// before it. One that appended nothing — a conflict, or guards that held
// with nothing to write — has no entry to wait for, so it waits here for
// the entry its outcome rests on. If that entry will never be published,
// its write threw and is unseen, and an answer drawn from it would contradict
// every read (CONTRACT.md, "A thrown write is unseen until resume()"), so
// the slot throws DbDegraded instead.
//
// The wait is also when a conflict becomes useful to report: until the
// write a plan lost to is published, every retry from a fresh snapshot
// loses again. A caller's retry loop spun through the whole fdatasync of a
// competing write — the CAS benchmark's average attempts went from 1.0 to
// 7-350 when the commit was pipelined. The wait is for the entry the
// outcome read, not for the whole head, whether the guards failed or held:
// under many writers the head always holds entries appended after the
// flush in progress began, and waiting for those would cost a second flush
// for nothing.
//
// A slot whose outcome the published state gives as well returns at once:
// it rests on what readers already see, and a conflict there is one a
// retry can see. This is the common case of a del that finds no key while
// other writes are in flight.
//
// It asks again at each publication rather than waiting for rests_on itself:
// a deleted key has no entry, so its conflict rests on the head's latest,
// which can be a flush later than the delete that won.
void DB::settle_unappended(const EngineSlot &slot) const {
  if (slot.rests_on == 0) return;
  for (std::uint64_t asked = 0;;) {
    const auto published = load_state();
    if (published->next_seq > slot.rests_on) return;
    if (published->closed) throw DbClosed{};
    // The wait ended with nothing published: the flush failed.
    if (published->next_seq == asked) throw DbDegraded{degraded_reason()};
    // TooOld here means the published state can no longer tell (more deletes
    // since dropped the ones the head read): that is no confirmation, so the
    // slot waits like on any disagreement. Returning instead would answer
    // from a write whose flush may still fail.
    const auto verdict =
        published->transient().validate_preconditions(slot.plan, deletes_);
    const auto same =
        slot.result ? verdict == TransientEngineState::Verdict::Holds
                    : verdict == TransientEngineState::Verdict::Conflict;
    if (same) return;
    asked = published->next_seq;
    wait_published(asked);
  }
}

void DB::wait_published(std::uint64_t sequence) const {
  std::unique_lock<std::mutex> lk{durable_mu_};
  durable_cv_.wait(lk, [&] {
#ifdef BYTECASK_TESTING
    if (test_in_sequence_wait_) test_in_sequence_wait_();
#endif
    const auto s = load_state();
    // mcdc-exempt(C3): close() takes the write barrier, which waits for the
    // flush this waiter's sequence is in, so by the time a state is closed
    // that flush has either published the sequence (C1) or degraded (C2).
    // The test stays so a waiter can never outlive the engine.
    return s->next_seq > sequence || refused(*s) || s->closed;
  });
}

auto DB::durable_sequence(std::uint64_t min_sequence,
                         std::chrono::milliseconds timeout) const
    -> std::uint64_t {
  const auto s = load_state();
  if (s->closed) throw DbClosed{};
  if (min_sequence == 0 || s->durable_seq >= min_sequence
      || timeout <= std::chrono::milliseconds{0}) {
    return s->durable_seq;
  }

  const auto reached = [&] {
#ifdef BYTECASK_TESTING
    if (test_in_sequence_wait_) test_in_sequence_wait_();
#endif
    const auto cur = load_state();
    return cur->durable_seq >= min_sequence || cur->closed;
  };
  std::unique_lock<std::mutex> lk{durable_mu_};
  // wait_for adds the timeout to now() in nanoseconds, which overflows for a
  // timeout such as milliseconds::max(). One past what the clock can
  // represent waits with no deadline.
  const auto now = std::chrono::steady_clock::now();
  const auto room = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::time_point::max() - now);
  if (timeout >= room) {
    durable_cv_.wait(lk, reached);
  } else {
    durable_cv_.wait_until(lk, now + timeout, reached);
  }
  const auto last = load_state();
  if (last->closed) throw DbClosed{};
  return last->durable_seq;
}

} // namespace bytecask

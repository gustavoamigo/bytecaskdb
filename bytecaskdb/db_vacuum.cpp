// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — vacuum

module;
#include <algorithm>
#include <cassert>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#ifdef BYTECASK_TESTING
#include "fault_injector.h"
#endif

module bytecask;

namespace bytecask {

namespace {

[[nodiscard]] auto vacuum_cancelled(const VacuumOptions &opts) -> bool {
  return opts.cancel != nullptr && opts.cancel->load(std::memory_order_relaxed);
}

// Records how long vacuum holds write_mu_. Declared right after the lock.
class HoldTimer {
public:
  explicit HoldTimer(std::atomic<std::int64_t> &longest) : longest_{longest} {}
  HoldTimer(const HoldTimer &) = delete;
  auto operator=(const HoldTimer &) -> HoldTimer & = delete;
  ~HoldTimer() {
    const auto held = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now() - start_)
                          .count();
    // vacuum_mu_ makes this the only writer.
    if (held > longest_.load(std::memory_order_relaxed))
      longest_.store(held, std::memory_order_relaxed);
  }

private:
  std::atomic<std::int64_t> &longest_;
  std::chrono::steady_clock::time_point start_{std::chrono::steady_clock::now()};
};

}  // namespace

// Thread-safe: vacuum_mu_ serialises concurrent vacuum() calls independently
// from write_mu_, so normal put/del/apply_batch calls are not blocked while
// vacuum scans and rewrites data — only the short steps that move its keys to
// the copy acquire write_mu_.
auto DB::vacuum(VacuumOptions opts) -> bool {
  std::lock_guard<std::mutex> vg{*vacuum_mu_};
  if (auto s = load_state(); s->closed) {
    throw DbClosed{};
  } else if (refused(*s)) {
    throw DbDegraded{degraded_reason()};
  }
  // Publishes scrape idle read caches; with no writes there are none, and
  // what the last writes retired stays pinned by whichever thread went idle
  // last. vacuum and stats are the entry points that keep running without
  // writes, so they scrape too.
  scrape_read_caches();

  // Drain in-flight background hint writes so that vacuum's
  // flush_hints_for call cannot race on the same .hint.tmp file.
  worker_.drain();

  // Validate committed_snap before doing any work.
  std::optional<std::uint64_t> committed_seq;
  if (opts.committed_snap != nullptr) {
    // Throws std::logic_error if moved from.
    const auto &cs = opts.committed_snap->named_state();
    const auto head = load_state_for_write();
    const auto cseq = cs.next_seq - 1;
    if (!cs.same_open(head->recent_writes.get())) {
      throw std::invalid_argument{
          "vacuum: committed_snap does not belong to this open database's "
          "history"};
    }
    assert(cseq < head->next_seq &&
           head->marker_at(cseq) == cs.marker_at(cseq));
    if (cseq == 0) return false;
    committed_seq = cseq;
  }

  // An earlier call failed after its keys began to move: finish that first.
  // Its source is still on disk, and registered beside the copy unless only
  // the unlink is left.
  if (vacuum_remap_) {
    if (vacuum_cancelled(opts)) return false;
    vacuum_run_remap();
    return true;
  }

  // An earlier whole-file drop, floor sweep, or failed copy cleanup left
  // files to unlink: retry them all without letting one persistent error
  // starve other vacuum work.
  std::exception_ptr pending_unlink_error;
  if (!vacuum_pending_unlinks_.empty()) {
    if (vacuum_cancelled(opts)) return false;
    const auto drained = vacuum_drain_pending_unlinks();
    pending_unlink_error = drained.first_error;
    if (drained.any_unlinked) {
      vacuum_sweep_redundant_floor_files();
      if (!pending_unlink_error) return true;
    }
  }

  // Remove any already-redundant 20-byte header-only floor files left by a
  // previous vacuum or crash before selecting the next compaction candidate.
  vacuum_sweep_redundant_floor_files();

  const auto effective_retain_after =
      committed_seq ? std::min(opts.retain_after, *committed_seq)
                    : opts.retain_after;

  // Snapshot file_stats and active-file info.
  FileStatsMap stats_snap;
  std::optional<std::uint32_t> active_id;
  std::uint64_t head_seq = 0;
  {
    auto s = load_state_for_write();
    stats_snap = s->file_stats;
    active_id = s->active_file_id;
    head_seq = s->next_seq > 0 ? s->next_seq - 1 : 0;
  }

  // Sealed files above the threshold, most fragmented first. Tombstones and
  // batch markers count as kept, not as fragmentation: a file is compacted
  // for its dead Puts, so a file holding nothing else has nothing to
  // reclaim. Nor has a file whose every entry is above effective_retain_after,
  // a source that still has an unremoved compaction copy on disk (creating a
  // second copy beside it would make open() reject the overlap as corrupt),
  // or a compacted copy whose source is still pending unlink (re-compacting
  // the copy into C2 would break the pending-source floor guard and let floor
  // sweep drop older floor files before S is gone).
  auto has_pending_copy_for = [&](std::uint32_t fid) {
    for (const auto &u : vacuum_pending_unlinks_) {
      if (u.source_file_id == fid) return true;
    }
    return false;
  };
  std::vector<std::pair<double, std::uint32_t>> candidates;
  for (const auto [fid, fs] : stats_snap.all()) {
    if (fid == active_id) continue;
    if (fs.total_bytes == 0) continue;
    if (fs.min_sequence > effective_retain_after) continue;
    if (has_pending_copy_for(fid)) continue;
    if (has_pending_source_for_copy(fid)) continue;
    const auto frag = static_cast<double>(fs.reclaimable_bytes()) /
                      static_cast<double>(fs.total_bytes);
    if (frag > 0.0 && frag > opts.fragmentation_threshold)
      candidates.emplace_back(frag, fid);
  }
  std::ranges::sort(candidates, std::greater<>{});

  const bool committed_older_than_head =
      committed_seq.has_value() && *committed_seq < head_seq;

  bool did_work = false;
  for (const auto &[frag, fid] : candidates) {
    if (vacuum_cancelled(opts)) return false;
    const auto target = *stats_snap.get(fid);
    // Fast path: nothing in the file needs keeping — skip the scan and drop
    // it. Skipped when committed_snap is older than head because live_bytes
    // reflects head, not committed_snap. A tombstone may need keeping even
    // with no live key left: dropping it could let recovery resurrect a Put
    // it shadows in an older file, and only compaction decides which
    // tombstones can go. Nor may a file go whole while it holds an entry
    // above effective_retain_after, or a change marker, which is kept for ever.
    if (!committed_older_than_head &&
        target.live_bytes == 0 && target.tombstone_bytes == 0 &&
        target.change_marker_bytes == 0 &&
        target.max_sequence <= effective_retain_after) {
      const auto decision_seq = committed_seq.value_or(head_seq);
      vacuum_remove_file(fid, decision_seq);
      did_work = true;
      break;
    }
    // Compaction returns false when it cannot make the file smaller: every
    // dead entry in it may be above effective_retain_after or still live in
    // committed_snap. The next candidate may still have something to reclaim.
    if (vacuum_compact_file(fid, opts)) {
      did_work = true;
      break;
    }
    if (vacuum_cancelled(opts)) return false;
  }
  if (!did_work) {
    if (vacuum_cancelled(opts)) return false;
  }
  if (pending_unlink_error) std::rethrow_exception(pending_unlink_error);
  return did_work;
}

// Scans source_file and copies live entries into dest_file.
// Live Puts (still current in snap->key_dir for source_file_id), Puts still
// live in committed_state (matched strictly by sequence, never file_id/offset,
// since a prior compaction may have relocated them), entries above
// effective_retain_after, the tombstones recovery found still needed or never
// examined, and BulkBegin/BulkEnd/ChangeMarker entries are emitted.
// Incomplete batches at EOF are silently discarded by the iterator.
auto DB::vacuum_scan_and_copy(
    const std::shared_ptr<const EngineState> &snap,
    const DataFile &source_file, WritableDataFile &dest_file,
    std::uint32_t source_file_id, const NeededTombstones &needed,
    const VacuumOptions &opts, std::uint64_t effective_retain_after,
    const EngineState *committed_state) -> VacuumScanResult {
  VacuumScanResult result;

  // The source is scanned in file order, where sequences ascend.
  auto track_seq = [&](std::uint64_t seq) {
    if (result.min_sequence == 0) result.min_sequence = seq;
    if (seq > result.max_sequence) result.max_sequence = seq;
  };

  auto emit_entry = [&](const DataEntry &entry, Offset entry_off) {
    switch (entry.entry_type) {
    case EntryType::Put: {
      const auto existing = kd_get(snap->key_dir, entry.key, snap->kd_ctx());
      // A location names one record, so an entry still at this one is this
      // record, sequence and all.
      if (existing && existing->file_id() == source_file_id &&
          existing->file_offset() == entry_off) {
        const auto new_off =
            dest_file.append_entry(entry.sequence, EntryType::Put, entry.key,
                             entry.value);
        const auto val_size = narrow<std::uint32_t>(entry.value.size());
        const auto sz = entry_size(entry.key.size(), entry.value.size());
        result.live_bytes += sz;
        result.total_bytes += sz;
        track_seq(entry.sequence);
        result.mappings.push_back({std::vector<std::byte>{entry.key.begin(),
                                                          entry.key.end()},
                                   entry_off, new_off, entry.sequence,
                                   val_size});
      } else {
        // Dead in head: keep as history if still live in committed_state
        // (matched strictly by sequence, NOT file_id/offset) or above
        // effective_retain_after. Counted in total_bytes only — NOT live_bytes
        // and NOT mappings — so scan.live_bytes == counted stays exact (#952).
        bool keep_as_history = entry.sequence > effective_retain_after;
        if (!keep_as_history && committed_state != nullptr) {
          const auto c_existing = kd_get(committed_state->key_dir, entry.key,
                                         committed_state->kd_ctx());
          if (c_existing && c_existing->sequence() == entry.sequence) {
            keep_as_history = true;
          }
        }
        if (keep_as_history) {
          std::ignore = dest_file.append_entry(entry.sequence, EntryType::Put,
                                               entry.key, entry.value);
          result.total_bytes += entry_size(entry.key.size(), entry.value.size());
          track_seq(entry.sequence);
        }
      }
      break;
    }
    case EntryType::Delete:
    case EntryType::RangeDel: {
      // A tombstone no older Put in another file needs goes with its file.
      if (entry.sequence <= effective_retain_after &&
          needed.droppable(entry.sequence)) {
        ++result.tombstones_dropped;
        break;
      }
      std::ignore = dest_file.append_entry(entry.sequence, entry.entry_type,
                                           entry.key, entry.value);
      const auto sz = entry_size(entry.key.size(), entry.value.size());
      result.total_bytes += sz;
      result.tombstone_bytes += sz;
      track_seq(entry.sequence);
      break;
    }
    case EntryType::ChangeMarker: {
      // Kept for ever: the identity of the history from here on (#397).
      std::ignore = dest_file.append_entry(entry.sequence, entry.entry_type,
                                           {}, entry.value);
      const auto sz = entry_size(0, entry.value.size());
      result.total_bytes += sz;
      result.change_marker_bytes += sz;
      track_seq(entry.sequence);
      break;
    }
    case EntryType::BulkBegin:
    case EntryType::BulkEnd:
      std::ignore =
          dest_file.append_entry(entry.sequence, entry.entry_type, {}, {});
      // A marker occupies a header and a CRC in the compacted file, exactly
      // as it did in the file the write path produced. Counting it keeps
      // total_bytes equal to the file's size on disk — which is what
      // recovery seeds it from — and keeps every published offset inside it.
      result.total_bytes += kHeaderSize + kCrcSize;
      result.marker_bytes += kHeaderSize + kCrcSize;
      track_seq(entry.sequence);
      break;
    }
  };

  for (const auto &[entry, entry_off] : scan_committed(source_file)) {
#ifdef BYTECASK_TESTING
    if (test_vacuum_scan_entry_) test_vacuum_scan_entry_();
#endif
    if (vacuum_cancelled(opts)) {
      result.cancelled = true;
      break;
    }
    emit_entry(entry, entry_off);
  }

  return result;
}

// A record left out as superseded is gone for good once the source is
// unlinked, but what superseded it may be a sync=false write a crash can
// still lose, taking the key's last durable value with it (#245). So
// everything the scan saw becomes durable before the source can go.
void DB::vacuum_make_durable(const EngineState &snap) {
  const auto decided_at = snap.next_seq > 0 ? snap.next_seq - 1 : 0;
  auto current = load_state_for_write();
  if (current->durable_seq >= decided_at) return;
  // A sync after a failed one proves nothing (#231).
  if (refused(*current)) throw DbDegraded{degraded_reason()};
  auto t = current->transient();
  sync_active_file(t, current, "vacuum");
  store_state(current, std::move(t).persistent());
}

void DB::vacuum_publish_drop(const std::shared_ptr<const EngineState> &current,
                             TransientEngineState t, std::uint32_t file_id) {
  store_state(current, std::move(t).persistent());
  // store_state degrades instead of publishing a state that breaks an
  // invariant; the published one then still reads the file.
  if (load_state()->files.contains(file_id)) throw DbDegraded{degraded_reason()};
}

// Builds on the prepared head, as a commit group does, so a step waits for no
// flush: the next one publishes what it moved. No key and no sequence
// changes, so write paths and validations prepared in an earlier head hold,
// and head_generation_ stays.
auto DB::vacuum_move_step(std::span<const VacuumMapping> keys) -> std::size_t {
  std::lock_guard<std::mutex> lk{*write_mu_};
  const HoldTimer timer{counters_.vacuum_longest_hold_ns};
  // Decided on the published state, as for a commit group (execute_group).
  if (refused(*load_state())) throw DbDegraded{degraded_reason()};
  const auto current = load_head();
  auto t = current->transient();
  const auto moved = t.apply_vacuum_move(*vacuum_remap_, keys);
  if (moved > 0) advance_head(std::move(t).persistent());
  return moved;
}

auto DB::vacuum_drop_source() -> bool {
  std::lock_guard<std::mutex> lk{*write_mu_};
  const HoldTimer timer{counters_.vacuum_longest_hold_ns};
  const auto role = quiesce();
  const auto current = load_state_for_write();
  if (refused(*current)) throw DbDegraded{degraded_reason()};
  auto t = current->transient();
  if (!t.apply_vacuum_finish(*vacuum_remap_)) return false;
  vacuum_publish_drop(current, std::move(t), vacuum_remap_->source->id());
  return true;
}

void DB::vacuum_run_remap() {
  const std::span<const VacuumMapping> keys{vacuum_remap_->scan.mappings};
  const auto source_id = vacuum_remap_->source->id();
  // Reserve a slot before publishing the drop so moving source to
  // vacuum_pending_unlinks_ on an unlink failure cannot allocate.
  vacuum_pending_unlinks_.reserve(vacuum_pending_unlinks_.size() + 1);
  for (bool from_published = false; load_state()->files.contains(source_id);
       from_published = true) {
    std::size_t moved = 0;
    for (std::size_t at = 0; at < keys.size(); at += vacuum_step_keys_) {
      const auto start = std::chrono::steady_clock::now();
      moved += vacuum_move_step(
          keys.subspan(at, std::min(vacuum_step_keys_, keys.size() - at)));
#ifdef BYTECASK_TESTING
      if (test_after_vacuum_step_) test_after_vacuum_step_();
#endif
      // std::mutex is not fair: without a pause the next step takes the lock
      // again before a writer waiting for it wakes, and the steps stall
      // writers as one long hold would (vacuum_remap_design.md).
      std::this_thread::sleep_for(std::max<std::chrono::nanoseconds>(
          std::chrono::microseconds{50},
          std::chrono::steady_clock::now() - start));
    }
    if (vacuum_drop_source()) break;
    // A failed flush drops the steps it did not publish, and resume() can
    // follow it between two steps. The source's live bytes say so. The first
    // pass may start on steps an earlier call left unpublished, so it may
    // move nothing and still lose those; a later one starts on a published
    // state, as the barrier above left it.
    if (moved == 0 && from_published) {
      throw std::logic_error{std::format(
          "vacuum: '{}' has live bytes no key accounts for; it is kept",
          vacuum_remap_->source->path().string())};
    }
  }

  auto done = std::move(*vacuum_remap_);
  vacuum_remap_.reset();
  // Bytes reclaimed = the shrinkage, not source - live_bytes: the compacted
  // file also carries the tombstones and markers that had to be preserved.
  counters_.vacuum_bytes_reclaimed.fetch_add(
      static_cast<std::int64_t>(done.source_bytes - done.scan.total_bytes),
      std::memory_order_relaxed);
  counters_.vacuum_tombstones_dropped.fetch_add(
      static_cast<std::int64_t>(done.scan.tombstones_dropped),
      std::memory_order_relaxed);
  counters_.files_opened.fetch_add(1, std::memory_order_relaxed);
  // Hand source off to vacuum_unlink_dropped_file: if unlinking fails, source
  // is tracked in vacuum_pending_unlinks_ with copy_id rather than blocking
  // vacuum_remap_, so later vacuums retry it without starving other candidates
  // while keeping copy_id's vacuum_floor from superseding older floor files.
  const auto copy_id = done.copy->id();
  vacuum_unlink_dropped_file(std::move(done.source), copy_id);
  // Now that source is unlinked, sync the directory before unlinking any
  // older 20-byte header-only floor files whose vacuum_floor is <= copy's.
  vacuum_sweep_redundant_floor_files();
}

auto DB::has_pending_source_for_copy(std::uint32_t fid) const noexcept
    -> bool {
  for (const auto &u : vacuum_pending_unlinks_) {
    if (u.copy_file_id == fid) return true;
  }
  return false;
}

// Unlinks the old hint and data files from the filesystem. Existing readers
// continue via their open fds (POSIX: pread succeeds on unlinked files).
// Removes .hint before .data (matching recovery, resume, and truncate_after)
// so a failed hint unlink never leaves .hint behind after .data is gone.
auto DB::vacuum_unlink_old_file(const DataFile &old_file) -> bool {
#ifdef BYTECASK_TESTING
  // The state is committed and the compacted file is on disk; failing here
  // is the kill inside vacuum's publish window, with the source left behind.
  FAULT_INJECTION(io_vacuum_compact_unlink);
#endif
  const auto old_hint_path =
      dir_ / (old_file.path().stem().string() + ".hint");
  (void)std::filesystem::remove(old_hint_path);
  const bool removed_data = std::filesystem::remove(old_file.path());
  // Its frames would otherwise hold a frame each until the SIEVE hand came
  // round, which in a pool that rarely misses is a long time. Both caches key
  // by the file's serial: what a reader still on an older state adds after
  // this is never found by the file that later reuses its id.
  const auto serial = old_file.serial();
  if (pool_) {
    pool_->release_file(serial, old_file.size());
  }
  change_index_->forget(serial);
  if (removed_data) {
    counters_.vacuum_files_unlinked.fetch_add(1, std::memory_order_relaxed);
  }
  return removed_data;
}

auto DB::vacuum_drain_pending_unlinks() -> DrainPendingResult {
  DrainPendingResult res;
  std::size_t kept = 0;
  for (std::size_t i = 0; i < vacuum_pending_unlinks_.size(); ++i) {
    auto &item = vacuum_pending_unlinks_[i];
    try {
      if (item.file) {
        if (vacuum_unlink_old_file(*item.file)) res.any_unlinked = true;
      } else {
        const auto stem = item.path.stem().string();
        const auto hint_tmp = dir_ / (stem + ".hint.tmp");
        const auto hint = dir_ / (stem + ".hint");
        (void)std::filesystem::remove(hint_tmp);
        (void)std::filesystem::remove(hint);
        const bool removed = std::filesystem::remove(item.path);
        // Make removing a leftover compaction copy durable BEFORE erasing its
        // source_file_id guard: otherwise a subsequent compaction of the same
        // source plus a power cut could resurrect the first copy beside the
        // second copy, causing open() to reject the overlap as corrupt.
        if (item.source_file_id) {
          sync_directory(dir_, "io_dir_sync_vacuum_copy_cleanup");
        }
        if (removed) res.any_unlinked = true;
        prune_uncommitted_file(item.path);
      }
    } catch (...) {
      if (!res.first_error) res.first_error = std::current_exception();
      if (kept != i) {
        vacuum_pending_unlinks_[kept] = std::move(item);
      }
      ++kept;
    }
  }
  vacuum_pending_unlinks_.erase(
      vacuum_pending_unlinks_.begin() + static_cast<std::ptrdiff_t>(kept),
      vacuum_pending_unlinks_.end());
  return res;
}

void DB::vacuum_unlink_dropped_file(
    std::shared_ptr<DataFile> old_file,
    std::optional<std::uint32_t> copy_file_id) {
  try {
    (void)vacuum_unlink_old_file(*old_file);
  } catch (...) {
    // Capacity was reserved before publishing the drop, so push_back cannot
    // allocate.
    vacuum_pending_unlinks_.push_back(
        {std::move(old_file), {}, std::nullopt, copy_file_id});
    throw;
  }
}

// Removes staged/placed vacuum files on any early exit or failure before the
// copy becomes part of published state. Paths and vector capacity are
// pre-allocated before renameDataFileExclusive so if removing a placed .data
// file fails under the same fault (e.g. cascade), recording it in
// vacuum_pending_unlinks_ performs zero heap allocations.
struct DB::VacuumCopyCleanup {
  DB *db;
  std::filesystem::path tmp_path;
  std::filesystem::path final_path;
  std::filesystem::path hint_tmp_path;
  std::filesystem::path hint_path;
  std::filesystem::path pending_path;
  std::filesystem::path uncommitted_path;
  std::optional<std::uint32_t> source_file_id{};
  bool placed{false};
  bool armed{true};
  ~VacuumCopyCleanup() {
    if (!armed) return;
    if (!placed) {
      std::error_code ec;
      std::filesystem::remove(tmp_path, ec);
      return;
    }
    // Remove .hint.tmp (staging; open() cleans it if removal fails), then
    // .hint before .data. If removing .hint fails, leave .data on disk and
    // record it so the next vacuum() retries removing both together instead of
    // leaving an orphaned .hint behind.
    std::error_code ec;
    std::filesystem::remove(hint_tmp_path, ec);
    ec.clear();
    std::filesystem::remove(hint_path, ec);
    if (!ec) {
      std::filesystem::remove(final_path, ec);
    }
    bool need_record = static_cast<bool>(ec);
    if (!need_record) {
      if (source_file_id) {
        // Make removing a placed compaction copy durable BEFORE allowing its
        // source to be compacted again; if syncing fails, record the path so
        // vacuum_drain_pending_unlinks() keeps source_file_id guarded until
        // the directory sync succeeds.
        try {
          sync_directory(db->dir_, "io_dir_sync_vacuum_copy_cleanup");
        } catch (...) {
          need_record = true;
        }
      }
    }
    if (need_record) {
      db->record_unremoved_vacuum_file(std::move(pending_path),
                                       std::move(uncommitted_path),
                                       source_file_id);
    }
  }
};

void DB::record_unremoved_vacuum_file(
    std::filesystem::path pending_path,
    std::filesystem::path uncommitted_path,
    std::optional<std::uint32_t> source_file_id) noexcept {
  // Capacity in vacuum_pending_unlinks_ was reserved before placing the copy
  // while holding vacuum_mu_, so push_back cannot allocate or throw.
  assert(vacuum_pending_unlinks_.size() < vacuum_pending_unlinks_.capacity());
  vacuum_pending_unlinks_.push_back(
      {nullptr, std::move(pending_path), source_file_id, std::nullopt});
  try {
    std::lock_guard<std::mutex> lk{*write_mu_};
    uncommitted_files_.push_back({std::move(uncommitted_path), std::nullopt});
  } catch (...) {
    // Best-effort resume() hint only; vacuum_pending_unlinks_ already holds
    // the mandatory source_file_id guard and retry entry.
  }
}

void DB::rename_vacuum_copy(VacuumCopyCleanup &cleanup,
                            const std::string &stem) {
  // Pre-allocate every path and reserve vector capacity BEFORE placing the
  // copy on disk so unwinding or a post-placement rename error can never drop
  // the tracking record on OOM.
  cleanup.hint_tmp_path = dir_ / (stem + ".hint.tmp");
  cleanup.hint_path = dir_ / (stem + ".hint");
  cleanup.pending_path = cleanup.final_path;
  cleanup.uncommitted_path = cleanup.final_path;
  vacuum_pending_unlinks_.reserve(vacuum_pending_unlinks_.size() + 1);
  {
    std::lock_guard<std::mutex> lk{*write_mu_};
    uncommitted_files_.reserve(uncommitted_files_.size() + 1);
  }
  try {
    renameDataFileExclusive(cleanup.tmp_path, cleanup.final_path);
  } catch (...) {
    // If renameDataFileExclusive failed after placing final_path (e.g.
    // post-rename EIO, or link() fallback whose rollback unlink also failed),
    // remove final_path regardless of tmp_path's state — EEXIST already
    // panicked, so any file at final_path was placed by this call.
    std::error_code ec;
    const bool removed = std::filesystem::remove(cleanup.final_path, ec);
    bool need_record = static_cast<bool>(ec);
    if (!need_record) {
      if (removed) {
        if (cleanup.source_file_id) {
          try {
            sync_directory(dir_, "io_dir_sync_vacuum_copy_cleanup");
          } catch (...) {
            need_record = true;
          }
        }
      }
    }
    if (need_record) {
      record_unremoved_vacuum_file(std::move(cleanup.pending_path),
                                   std::move(cleanup.uncommitted_path),
                                   cleanup.source_file_id);
    }
    throw;
  }
}

// Rewrites a sealed file into a new sealed file containing only live
// entries, markers and the tombstones still needed. Called under vacuum_mu_,
// not write_mu_.
// The new data file is written to .data.tmp, then renamed atomically.
// The old file is deferred for cleanup when no readers reference it.
auto DB::vacuum_compact_file(std::uint32_t file_id, const VacuumOptions &opts)
    -> bool {
  auto snap = load_state_for_write();
  // Advisory: the write path may take the last id before the reservation
  // below, which checks again under the barrier and removes the copy. Here
  // so a vacuum that cannot finish does not usually copy the file first.
  if (file_ids_left() == 0) throw file_ids_exhausted();
  auto source = *snap->files.get(file_id);
  const auto &old_file = *source;
  const auto old_stats = *snap->file_stats.get(file_id);
  const auto head_seq = snap->next_seq > 0 ? snap->next_seq - 1 : 0;
  const auto decision_seq = opts.committed_snap != nullptr
                                ? opts.committed_snap->sequence()
                                : head_seq;
  const auto effective_retain_after =
      opts.committed_snap != nullptr
          ? std::min(opts.retain_after, decision_seq)
          : opts.retain_after;
  const EngineState *committed_state =
      (opts.committed_snap != nullptr && decision_seq < head_seq)
          ? &opts.committed_snap->named_state()
          : nullptr;
  const auto new_floor = std::max(old_stats.vacuum_floor, decision_seq);

  const auto stem = make_data_file_stem();
  const auto tmp_data_path = dir_ / (stem + ".data.tmp");
  const auto final_data_path = dir_ / (stem + ".data");

  // Until its keys start to move, vacuum's copy is removed on every exit —
  // the early returns below and any failure: scan, copy, sync, shrink, the
  // rename, and after the rename the directory sync, the open and the hint. A
  // vacuum retried under a persistent fault (ENOSPC, EMFILE) would otherwise
  // leave a full copy behind per attempt, and the next open runs a recovery
  // pass per copy (#235, #304). Until then no state has the copy, so nothing
  // reads it. A removal that fails under the same fault, or that a power cut
  // loses, is left to recovery, which deletes a .data.tmp and a placed copy
  // beside its source at open; it must not replace the exception in flight.
  VacuumCopyCleanup cleanup{this, tmp_data_path, final_data_path, {}, {}, {}, {},
                            file_id};

  VacuumScanResult scan;
  {
#ifdef BYTECASK_TESTING
    FAULT_INJECTION(io_vacuum_compact_tmp_create);
#endif
    auto tmp_file = createUnregisteredDataFileForWrite(
        dir_, stem, ".data.tmp", rotation_threshold_,
        stagingBackend(io_backend_), new_floor);
    scan = vacuum_scan_and_copy(snap, old_file, *tmp_file, file_id,
                                needed_tombstones_, opts,
                                effective_retain_after, committed_state);
    if (scan.cancelled) return false;
    // The scan and this count come from one immutable state, so they agree
    // unless the key directory cannot find a key the file holds. Going on
    // would drop that key's record for good (#952). Nothing is changed yet,
    // and a reopen builds the key directory afresh.
    if (const auto counted = old_stats.live_bytes;
        scan.live_bytes != counted) {
      throw std::runtime_error{std::format(
          "vacuum: found {} live bytes in '{}' where the engine counts {}; "
          "the file is kept. Reopen the database to rebuild its key directory.",
          scan.live_bytes, old_file.path().string(), counted)};
    }
    tmp_file->sync();
#ifdef BYTECASK_TESTING
    FAULT_INJECTION(io_vacuum_compact_shrink);
#endif
    tmp_file->shrink_to_fit();
  }

  // Nothing to reclaim: every byte in this file is live data, a needed
  // tombstone or a batch marker, and compaction must preserve all three.
  // Publishing an identical file would churn I/O for nothing.
  const auto old_total = old_stats.total_bytes;
  if (scan.total_bytes >= old_total) return false;
  // Nothing left at all: every Put was dead and every tombstone could go.
  // Remove the file (writing a 20-byte header-only floor file only if no
  // other sealed file already carries a vacuum_floor >= new_floor).
  if (scan.total_bytes == 0) {
    vacuum_remove_file(file_id, decision_seq);
    counters_.vacuum_tombstones_dropped.fetch_add(
        static_cast<std::int64_t>(scan.tombstones_dropped),
        std::memory_order_relaxed);
    return true;
  }

  // Neighbouring keys share a leaf, which a step then copies once.
  std::ranges::sort(scan.mappings, [](const auto &a, const auto &b) {
    return btree_detail::compare_bytes(a.key, b.key) < 0;
  });

#ifdef BYTECASK_TESTING
  FAULT_INJECTION(io_vacuum_compact_rename);
#endif
  // Exclusive placement, not std::filesystem::rename: vacuum stages its copy
  // holding only vacuum_mu_, so a concurrent rotation can mint this stem
  // between here and the staging create. renameDataFileExclusive refuses the
  // target instead of replacing it.
  rename_vacuum_copy(cleanup, stem);
  // Placed: from here the copy is the final file and the hint flush_hints_for
  // writes for it, staged or renamed, hint first as recovery removes them.
  // Only once the rename succeeded: until then the final name may be a file
  // rotation minted. Frames the hint scan admits under the buffer pool are
  // left to eviction if the copy goes: they are keyed by the copy's serial,
  // which is never reused.
  cleanup.placed = true;
  // The source is unlinked once this commits. Were that unlink durable and
  // the rename not, the next open would find only .data.tmp, delete it as
  // staging, and lose every live entry the source held.
  sync_directory(dir_, "io_dir_sync_vacuum");
#ifdef BYTECASK_TESTING
  // *Orphaned .data files* in docs/correctness_validation.md: the rename
  // completed and no key moved. The compacted file is on disk under its final
  // name while no state has it; cleanup removes it.
  FAULT_INJECTION(io_vacuum_compact_post_rename);
  if (test_before_vacuum_commit_) test_before_vacuum_commit_();
#endif
  // The last check: past it are the hint scan of the copy and the remap.
  if (vacuum_cancelled(opts)) return false;

  // Reserve the destination id before opening the file, so the file carries
  // it from construction — the buffer pool keys frames by its serial. Under
  // the barrier: the write path checks for a free id and then takes one, and
  // nothing may take it in between. If the vacuum stops before keys move,
  // the copy's DataFile goes and the id comes back.
  //
  // Placing final_data_path above before vacuum_make_durable is crash-safe:
  // source stays on disk until vacuum_run_remap finishes, so a power cut
  // before source is unlinked leaves both files overlapping on the copied
  // sequences and recovery_undo_interrupted_vacuum deletes final_data_path
  // (after is_compaction_of verifies it) rather than adopting its header
  // vacuum_floor.
  std::shared_ptr<const FileId> dest_id;
  {
    WriteBarrier barrier{*this};
    vacuum_make_durable(*snap);
    dest_id = reserve_file_id();
  }

  auto new_file = openDataFileForRead(final_data_path, io_backend_, pool_,
                                      std::move(dest_id));
  flush_hints_for(new_file, dir_);

  // From here a failure keeps the copy: published states may read it.
  vacuum_remap_ = VacuumRemap{std::move(source), std::move(new_file),
                              std::move(scan), old_total};
  cleanup.armed = false;
  vacuum_run_remap();
  return true;
}

// Removes a sealed file that has no live keys and nothing compaction would
// keep: no tombstone (vacuum() checks) or none still needed (the compaction
// that found its output empty). If no other remaining sealed file already
// carries vacuum_floor >= new_floor, stages and installs a 20-byte header-only
// floor .data file first so max_vacuum_floor stays durable and monotonic.
// Called under vacuum_mu_.
void DB::vacuum_remove_file(std::uint32_t file_id, std::uint64_t decision_seq) {
  auto snap = load_state_for_write();
  const auto old_stats = *snap->file_stats.get(file_id);
  const auto old_total = old_stats.total_bytes;
  const auto new_floor = std::max(old_stats.vacuum_floor, decision_seq);

  bool covered_by_other = (new_floor == 0);
  if (!covered_by_other) {
    for (const auto [fid, fs] : snap->file_stats.all()) {
      assert(!snap->is_vacuum_copy(fid));
      if (fid == file_id || fid == snap->active_file_id) {
        continue;
      }
      if (has_pending_source_for_copy(fid)) continue;
      if (fs.vacuum_floor >= new_floor) {
        covered_by_other = true;
        break;
      }
    }
  }

  if (covered_by_other) {
    if (new_floor > 0) {
      // Ensure the covering sealed file (and any prior unlink of its own
      // compaction source) is durable BEFORE dropping and unlinking file_id:
      // on a filesystem that persists unlink(file_id) without persisting an
      // earlier unlink(source), recovery would undo the covering copy and
      // regress vacuum_floor() back to 0.
      sync_directory(dir_, "io_dir_sync_vacuum_covered_drop");
    }
    auto old_file = *snap->files.get(file_id);
    vacuum_pending_unlinks_.reserve(vacuum_pending_unlinks_.size() + 1);
    {
      WriteBarrier barrier{*this};
      vacuum_make_durable(*snap);
      const auto current = load_state_for_write();
      auto t = current->transient();
      t.apply_remove_file(file_id);
      vacuum_publish_drop(current, std::move(t), file_id);
    }
    counters_.vacuum_bytes_reclaimed.fetch_add(
        static_cast<std::int64_t>(old_total), std::memory_order_relaxed);
    vacuum_unlink_dropped_file(std::move(old_file));
    return;
  }

  // No remaining sealed file carries vacuum_floor >= new_floor: persist a
  // 20-byte header-only floor .data file before dropping file_id.
  if (file_ids_left() == 0) throw file_ids_exhausted();
  // Make every write in snap (including decision_seq) durable BEFORE the
  // header-only floor file appears under its final name, so a power cut can
  // never leave a floor file whose vacuum_floor exceeds durable_seq.
  {
    WriteBarrier barrier{*this};
    vacuum_make_durable(*snap);
  }

  const auto stem = make_data_file_stem();
  const auto tmp_data_path = dir_ / (stem + ".data.tmp");
  const auto final_data_path = dir_ / (stem + ".data");

  VacuumCopyCleanup cleanup{this, tmp_data_path, final_data_path, {}, {}, {}, {},
                            std::nullopt};

  {
#ifdef BYTECASK_TESTING
    FAULT_INJECTION(io_vacuum_compact_tmp_create);
#endif
    auto tmp_file = createUnregisteredDataFileForWrite(
        dir_, stem, ".data.tmp", 0, stagingBackend(io_backend_), new_floor);
    tmp_file->sync();
  }

#ifdef BYTECASK_TESTING
  FAULT_INJECTION(io_vacuum_compact_rename);
#endif
  rename_vacuum_copy(cleanup, stem);
  cleanup.placed = true;
  sync_directory(dir_, "io_dir_sync_vacuum");

  std::shared_ptr<const FileId> dest_id;
  {
    WriteBarrier barrier{*this};
    dest_id = reserve_file_id();
  }

  auto floor_file = openDataFileForRead(final_data_path, io_backend_, pool_,
                                        std::move(dest_id));
  flush_hints_for(floor_file, dir_);

  auto old_file = *snap->files.get(file_id);
  vacuum_pending_unlinks_.reserve(vacuum_pending_unlinks_.size() + 1);
  {
    WriteBarrier barrier{*this};
    const auto current = load_state_for_write();
    if (refused(*current)) throw DbDegraded{degraded_reason()};
    auto t = current->transient();
    t.apply_install_floor_file(std::move(floor_file));
    t.apply_remove_file(file_id);
    vacuum_publish_drop(current, std::move(t), file_id);
  }
  cleanup.armed = false;
  counters_.vacuum_bytes_reclaimed.fetch_add(
      static_cast<std::int64_t>(old_total), std::memory_order_relaxed);
  counters_.files_opened.fetch_add(1, std::memory_order_relaxed);
  vacuum_unlink_dropped_file(std::move(old_file));

  // Now that source is unlinked, sync the directory and drop any older
  // header-only floor files superseded by new_floor.
  vacuum_sweep_redundant_floor_files();
}

void DB::vacuum_sweep_redundant_floor_files() {
  auto find_redundant = [&](const EngineState &s) {
    std::uint64_t max_non_floor = 0;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> floor_files;
    for (const auto [fid, fs] : s.file_stats.all()) {
      assert(!s.is_vacuum_copy(fid));
      if (fid == s.active_file_id) continue;
      if (fs.total_bytes > 0) {
        if (!has_pending_source_for_copy(fid)) {
          max_non_floor = std::max(max_non_floor, fs.vacuum_floor);
        }
      } else if (fs.vacuum_floor > 0) {
        floor_files.emplace_back(fid, fs.vacuum_floor);
      }
    }
    std::vector<std::uint32_t> redundant;
    if (floor_files.empty()) return redundant;
    // Keep at most one header-only floor file — the highest one strictly above
    // max_non_floor (if any); every other header-only floor file is redundant.
    std::optional<std::uint32_t> survivor;
    std::uint64_t best_floor = max_non_floor;
    for (const auto &[fid, fl] : floor_files) {
      if (fl > best_floor) {
        best_floor = fl;
        survivor = fid;
      }
    }
    for (const auto &[fid, fl] : floor_files) {
      if (!survivor || fid != *survivor) redundant.push_back(fid);
    }
    return redundant;
  };

  // Cheap check before syncing the directory: normal vacuums with no older
  // header-only floor files pay zero directory syncs.
  if (find_redundant(*load_state()).empty()) return;

  // Make any preceding source unlink durable BEFORE unlinking a superseded
  // floor file so a power cut cannot undo the new compacted copy while
  // keeping the old floor file deleted.
  sync_directory(dir_, "io_dir_sync_vacuum_unlink");

  std::vector<std::shared_ptr<DataFile>> to_unlink;
  {
    WriteBarrier barrier{*this};
    const auto current = load_state_for_write();
    assert(!current->closed);
    if (refused(*current)) return;
    const auto redundant = find_redundant(*current);
    if (redundant.empty()) return;
    to_unlink.reserve(redundant.size());
    vacuum_pending_unlinks_.reserve(vacuum_pending_unlinks_.size() +
                                    redundant.size());
    auto t = current->transient();
    for (const auto fid : redundant) {
      to_unlink.push_back(*current->files.get(fid));
      t.apply_remove_file(fid);
    }
    store_state(current, std::move(t).persistent());
    // store_state degrades instead of publishing a state that breaks an
    // invariant; the published one then still reads the superseded floor files.
    if (load_state()->files.contains(redundant.front())) return;
  }
  std::exception_ptr unlink_error;
  for (auto &f : to_unlink) {
    try {
      (void)vacuum_unlink_old_file(*f);
    } catch (...) {
      if (!unlink_error) unlink_error = std::current_exception();
      vacuum_pending_unlinks_.push_back(
          {std::move(f), {}, std::nullopt, std::nullopt});
    }
  }
  if (unlink_error) std::rethrow_exception(unlink_error);
}

} // namespace bytecask

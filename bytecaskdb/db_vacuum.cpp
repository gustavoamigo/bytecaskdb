// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — vacuum

module;
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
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

  // An earlier call failed after its keys began to move: finish that first.
  // Its source is still on disk, and registered beside the copy unless only
  // the unlink is left.
  if (vacuum_remap_) {
    if (vacuum_cancelled(opts)) return false;
    vacuum_run_remap();
    return true;
  }

  // Snapshot file_stats and active-file info.
  FileStatsMap stats_snap;
  std::optional<std::uint32_t> active_id;
  {
    auto s = load_state_for_write();
    stats_snap = s->file_stats;
    active_id = s->active_file_id;
  }

  // Sealed files above the threshold, most fragmented first. Tombstones and
  // batch markers count as kept, not as fragmentation: a file is compacted
  // for its dead Puts, so a file holding nothing else has nothing to
  // reclaim. Nor has a file whose every entry is above retain_after.
  std::vector<std::pair<double, std::uint32_t>> candidates;
  for (const auto [fid, fs] : stats_snap.all()) {
    if (fid == active_id) continue;
    if (fs.total_bytes == 0) continue;
    if (fs.min_sequence > opts.retain_after) continue;
    const auto frag = static_cast<double>(fs.reclaimable_bytes()) /
                      static_cast<double>(fs.total_bytes);
    if (frag > 0.0 && frag > opts.fragmentation_threshold)
      candidates.emplace_back(frag, fid);
  }
  std::ranges::sort(candidates, std::greater<>{});

  for (const auto &[frag, fid] : candidates) {
    if (vacuum_cancelled(opts)) return false;
    const auto target = *stats_snap.get(fid);
    // Fast path: nothing in the file needs keeping — skip the scan and drop
    // it. A tombstone may need keeping even with no live key left: dropping
    // it could let recovery resurrect a Put it shadows in an older file, and
    // only compaction decides which tombstones can go. Nor may a file go
    // whole while it holds an entry above retain_after, or a change marker,
    // which is kept for ever.
    if (target.live_bytes == 0 && target.tombstone_bytes == 0 &&
        target.change_marker_bytes == 0 &&
        target.max_sequence <= opts.retain_after) {
      vacuum_remove_file(fid);
      return true;
    }
    // Compaction returns false when it cannot make the file smaller: every
    // dead entry in it may be above retain_after. The next candidate may
    // still have something to reclaim.
    if (vacuum_compact_file(fid, opts)) return true;
  }
  return false;
}

// Scans source_file and copies live entries into dest_file.
// Live Puts (still current in snap->key_dir for source_file_id), the
// tombstones recovery found still needed or never examined, and
// BulkBegin/BulkEnd markers are emitted.
// Incomplete batches at EOF are silently discarded by the iterator.
auto DB::vacuum_scan_and_copy(
    const std::shared_ptr<const EngineState> &snap,
    const DataFile &source_file, WritableDataFile &dest_file,
    std::uint32_t source_file_id, const NeededTombstones &needed,
    const VacuumOptions &opts) -> VacuumScanResult {
  VacuumScanResult result;
  const auto retain_after = opts.retain_after;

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
      } else if (entry.sequence > retain_after) {
        // Dead, but a follower may still need it: kept as history. It is
        // counted in total_bytes and not in live_bytes, so it stays
        // reclaimable for a later vacuum that may drop it.
        std::ignore = dest_file.append_entry(entry.sequence, EntryType::Put,
                                             entry.key, entry.value);
        result.total_bytes += entry_size(entry.key.size(), entry.value.size());
        track_seq(entry.sequence);
      }
      break;
    }
    case EntryType::Delete:
    case EntryType::RangeDel: {
      // A tombstone no older Put in another file needs goes with its file.
      if (entry.sequence <= retain_after && needed.droppable(entry.sequence)) {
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
  // Only vacuum drops a file, so a source the state no longer has was dropped
  // by a call that then failed to unlink it.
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

  vacuum_unlink_old_file(*vacuum_remap_->source);
  const auto done = std::move(*vacuum_remap_);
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
}

// Unlinks the old data and hint files from the filesystem. Existing readers
// continue via their open fds (POSIX: pread succeeds on unlinked files).
void DB::vacuum_unlink_old_file(const DataFile &old_file) {
#ifdef BYTECASK_TESTING
  // The state is committed and the compacted file is on disk; failing here
  // is the kill inside vacuum's publish window, with the source left behind.
  FAULT_INJECTION(io_vacuum_compact_unlink);
#endif
  const auto old_hint_path =
      dir_ / (old_file.path().stem().string() + ".hint");
  std::filesystem::remove(old_file.path());
  std::filesystem::remove(old_hint_path);
  // Its frames would otherwise hold a frame each until the SIEVE hand came
  // round, which in a pool that rarely misses is a long time. Both caches key
  // by the file's serial: what a reader still on an older state adds after
  // this is never found by the file that later reuses its id.
  const auto serial = old_file.serial();
  if (pool_) {
    pool_->release_file(serial, old_file.size());
  }
  change_index_->forget(serial);
  counters_.vacuum_files_unlinked.fetch_add(1, std::memory_order_relaxed);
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
  struct CopyCleanup {
    std::vector<std::filesystem::path> paths;
    bool armed{true};
    ~CopyCleanup() {
      if (!armed) return;
      std::error_code ec;
      for (const auto &p : paths) std::filesystem::remove(p, ec);
    }
  } cleanup{{tmp_data_path}};

  VacuumScanResult scan;
  {
#ifdef BYTECASK_TESTING
    FAULT_INJECTION(io_vacuum_compact_tmp_create);
#endif
    auto tmp_file = createUnregisteredDataFileForWrite(
        dir_, stem, ".data.tmp", rotation_threshold_,
        stagingBackend(io_backend_));
    scan = vacuum_scan_and_copy(snap, old_file, *tmp_file, file_id,
                                needed_tombstones_, opts);
    if (scan.cancelled) return false;
    // The scan and this count come from one immutable state, so they agree
    // unless the key directory cannot find a key the file holds. Going on
    // would drop that key's record for good (#952). Nothing is changed yet,
    // and a reopen builds the key directory afresh.
    if (const auto counted = snap->file_stats.get(file_id)->live_bytes;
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
  const auto old_total = snap->file_stats.get(file_id)->total_bytes;
  if (scan.total_bytes >= old_total) return false;
  // Nothing left at all: every Put was dead and every tombstone could go.
  // Remove the file rather than publish an empty one.
  if (scan.total_bytes == 0) {
    vacuum_remove_file(file_id);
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
  renameDataFileExclusive(tmp_data_path, final_data_path);
  // Placed: from here the copy is the final file and the hint flush_hints_for
  // writes for it, staged or renamed, hint first as recovery removes them.
  // Only once the rename succeeded: until then the final name may be a file
  // rotation minted. Frames the hint scan admits under the buffer pool are
  // left to eviction if the copy goes: they are keyed by the copy's serial,
  // which is never reused.
  cleanup.paths = {dir_ / (stem + ".hint.tmp"), dir_ / (stem + ".hint"),
                   final_data_path};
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
// that found its output empty). No I/O scan needed — just commit the state
// change and unlink the files. Called under vacuum_mu_.
void DB::vacuum_remove_file(std::uint32_t file_id) {
  auto snap = load_state_for_write();
  auto old_total = snap->file_stats.get(file_id)->total_bytes;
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
  vacuum_unlink_old_file(**snap->files.get(file_id));
}

} // namespace bytecask

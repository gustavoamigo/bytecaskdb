// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — the degraded state: syncing the active file, degrading and resume()

module;
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#ifdef BYTECASK_TESTING
#include "fault_injector.h"
#endif

module bytecask;

namespace bytecask {

namespace {

auto state_has_file_path(const EngineState &state,
                         const std::filesystem::path &path) noexcept -> bool {
  for (const auto [_, file] : state.files) {
    if (file->path().native() == path.native()) return true;
  }
  return false;
}

}  // namespace

void DB::prune_committed_files(const EngineState &state) noexcept {
  if (uncommitted_files_.empty()) return;
  std::erase_if(uncommitted_files_, [&](const UncommittedFile &entry) noexcept {
    return state_has_file_path(state, entry.path);
  });
}

void DB::prune_uncommitted_file(const std::filesystem::path &path) noexcept {
  std::lock_guard<std::mutex> lk{*write_mu_};
  if (uncommitted_files_.empty()) return;
  std::erase_if(uncommitted_files_, [&](const UncommittedFile &entry) noexcept {
    return entry.path.native() == path.native();
  });
}

void DB::cleanup_uncommitted_files(const EngineState &state) {
  // Walk from back to front (reverse creation order / descending sequence
  // order) so a power cut at any point leaves a contiguous prefix with no
  // sequence holes. Active files (entry.serial.has_value()) are mandatory: a
  // failure throws and keeps the engine degraded. Leftover vacuum copies
  // (!entry.serial) are redundant because their source is still published, so
  // removal here is best-effort and never blocks resume().
  std::size_t i = uncommitted_files_.size();
  while (i > 0) {
    --i;
    const auto &entry = uncommitted_files_[i];
    if (state_has_file_path(state, entry.path)) {
      uncommitted_files_.erase(uncommitted_files_.begin() +
                               static_cast<std::ptrdiff_t>(i));
      continue;
    }
    const auto stem = entry.path.stem().string();
    const auto hint_tmp = dir_ / (stem + ".hint.tmp");
    const auto hint = dir_ / (stem + ".hint");
    if (!entry.serial) {
      std::error_code ec;
      (void)std::filesystem::remove(hint_tmp, ec);
      const bool tmp_failed = static_cast<bool>(ec);
      ec.clear();
      (void)std::filesystem::remove(hint, ec);
      if (!ec) {
        (void)std::filesystem::remove(entry.path, ec);
      }
      if (!ec) {
        if (!tmp_failed) {
          uncommitted_files_.erase(uncommitted_files_.begin() +
                                   static_cast<std::ptrdiff_t>(i));
        }
      }
      continue;
    }
    if (pool_) {
      std::error_code sz_ec;
      const auto sz = std::filesystem::file_size(entry.path, sz_ec);
      if (!sz_ec) pool_->release_file(*entry.serial, sz);
    }
    (void)std::filesystem::remove(hint_tmp);
    (void)std::filesystem::remove(hint);
    (void)std::filesystem::remove(entry.path);
    // Always sync the directory before removing the entry: an earlier attempt
    // may have unlinked a file and then failed (remove [after]), leaving
    // remove() returning false here.
    sync_directory(dir_, "io_dir_sync_resume_cleanup");
    uncommitted_files_.erase(uncommitted_files_.begin() +
                             static_cast<std::ptrdiff_t>(i));
  }
}

void DB::sync_active_file(TransientEngineState &t,
                          const std::shared_ptr<const EngineState> &current,
                          std::string_view caller) {
  try {
    t.active_file().sync();
    counters_.fsyncs.fetch_add(1, std::memory_order_relaxed);
  } catch (...) {
    counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
    // Not t: what it holds past current, a promotion's marker, no caller was
    // promised, and a published sequence that is not durable reads as an
    // acknowledged write lost.
    degrade_from(current, [&] {
      return std::format(
          "{} fdatasync failed on '{}': writes acknowledged without sync are "
          "not confirmed durable. Call resume() to recover.",
          caller, t.active_file().path().string());
    });
    throw;
  }
  t.apply_sync(t.next_seq() > 0 ? t.next_seq() - 1 : 0);
}

void DB::deem_as_degraded(std::string reason) {
  store_state(load_state()->degraded_copy(std::move(reason)));
  // A waiter on a publication that will now never come re-checks and sees
  // the degrade. Not under durable_mu_ here — no caller holds it.
  { std::lock_guard<std::mutex> lk{durable_mu_}; }
  durable_cv_.notify_all();
}

void DB::seal_recovered_active_file(TransientEngineState &t) {
  auto &file = t.active_file();

  // The degrade may be a failed fdatasync, which on Linux leaves the pages
  // it covered clean without writing them (#231): every byte appended since
  // the last successful sync, sync=false writes included, reads back from
  // the cache and is not on the device, and file.sync() below would find
  // nothing to write. Rewriting the file and syncing it makes what reads
  // return durable before the scan reads it (throws → stays degraded). Up to
  // the logical end, where the scan stops: past it lie only the zero-filled
  // preallocation and the bytes of an append that failed.
  rewrite_durably(file.path(), file.size());

  // Scan the active file to find the last valid committed offset
  // and collect valid committed entries for key_dir replay. Entries written to
  // disk but never published to EngineState (sync-failure paths, degraded
  // transitions between IO and state publication) would otherwise be invisible
  // until cold restart. The scan goes through read_raw, a pread of the page
  // cache on every back-end — never the buffer pool's frames, which hold what
  // was appended rather than what the rewrite found and made durable.
  const auto active_stats = t.file_stats_.get(t.active_file_id());
  const auto published_entries = active_stats ? active_stats->total_bytes : 0;
  const auto published_extent = kDataFileHeaderSize + published_entries;

  Offset valid_offset = kDataFileHeaderSize;
  std::vector<ResumeEntry> committed;
  std::array<std::byte, kDataFileHeaderSize> hdr_buf{};
  const auto hdr_got = file.read_raw(0, hdr_buf);
  const auto parsed_hdr =
      hdr_got == kDataFileHeaderSize
          ? try_parse_data_file_header(std::span<const std::byte>{hdr_buf})
          : std::nullopt;
  if (!parsed_hdr) {
    if (published_entries > 0) {
      throw std::runtime_error{std::format(
          "resume: active file '{}' has a damaged or missing V02 header inside "
          "data already published (up to {}); refusing to truncate it. Reopen "
          "the database to recover what the file holds",
          file.path().string(), published_extent)};
    }
    // Nothing was ever published to this active file (its first write failed
    // and its header page was evicted to zeros): rewrite a fresh V02 header
    // before truncating to kDataFileHeaderSize and sealing.
    file.reset_empty_header();
  } else {
    try {
      auto iter = CommittedEntryIterator{
          DataFileIterator{file, kDataFileHeaderSize}};
      while (!(iter == std::default_sentinel)) {
        const auto &[entry, entry_off] = *iter;
        // Batch markers are collected like everything else. They have no key
        // directory effect — apply_resume says so once, in its switch — but
        // they do consume sequences, and the file's min/max bounds have to
        // count them or resume reports a min_sequence above a sequence the
        // file really contains. Hint files carry markers for the same reason,
        // so dropping them here made resume and a cold open disagree.
        // A range tombstone carries its exclusive upper bound in the value,
        // and apply_resume needs both bounds to suppress the range.
        auto range_end = entry.entry_type == EntryType::RangeDel
                             ? std::vector<std::byte>{entry.value.begin(),
                                                      entry.value.end()}
                             : std::vector<std::byte>{};
        committed.push_back({entry.sequence, entry.entry_type, entry_off,
                             narrow<std::uint32_t>(entry.value.size()),
                             {entry.key.begin(), entry.key.end()},
                             std::move(range_end),
                             entry.entry_type == EntryType::ChangeMarker
                                 ? decode_marker_id(entry.value)
                                 : 0});
        // Every entry yielded lies below the iterator's committed offset, so
        // recording it here keeps valid_offset in step with `committed` even
        // when the next entry is corrupt and ++iter throws.
        valid_offset = iter.committed_offset();
        ++iter;
      }
    } catch (const std::system_error &) {
      // An I/O error says nothing about the bytes — the next attempt may read
      // them fine. Truncating on it would destroy data over a transient fault.
      throw;  // stays degraded
    } catch (const std::runtime_error &) {
      // The scan stopped at an entry that does not parse. valid_offset is the
      // end of the last committed entry or batch before it; whether that is
      // a torn tail to trim or damage to refuse is decided below.
    }
  }
  // resume() trims what a failed write left behind: bytes appended but never
  // published. Everything below the published extent was acknowledged, and a
  // scan that stops short of it has found bytes readers were served that the
  // file no longer holds: damage, or sync=false writes a failed fdatasync
  // left undurable and the kernel evicted before the rewrite read them. The
  // key directory holds no older version to fall back to for the keys they
  // overwrote, so there is no consistent state to resume into, and resume()
  // refuses — before truncating, so the file is left exactly as it was found
  // and the engine stays degraded. A reopen recovers the state the device
  // holds. This is detection, not repair: resume() makes no promise about
  // what a damaged file still holds, only that it will not truncate
  // acknowledged bytes or report success over them.
  if (valid_offset < published_extent) {
    throw std::runtime_error{std::format(
        "resume: active file '{}' ends at offset {}, inside data already "
        "published (up to {}): damaged, or unsynced writes lost after a "
        "failed fdatasync; refusing to truncate it. Reopen the database to "
        "recover what the file holds",
        file.path().string(), valid_offset, published_extent)};
  }

  // Remove garbage bytes / orphaned batch markers via truncation.
  if (std::filesystem::file_size(file.path()) != valid_offset) {
#ifdef BYTECASK_TESTING
    FAULT_INJECTION(io_resume_truncate);
#endif
    file.truncate(valid_offset);  // throws std::system_error → stays degraded
  }

  // Sync the truncated file (may throw → stays degraded).
#ifdef BYTECASK_TESTING
  FAULT_INJECTION(io_resume_sync);
#endif
  file.sync();

  // Open the old active as read-only for hint generation.
  auto read_only_old = openDataFileForRead(file.path(), io_backend_, pool_,
                                           file.id_lease());

  // Dispatch hint generation — idempotent (flush_hints_for skips files
  // whose .hint already exists).
  dispatch_hint(read_only_old);

  // Build the new state. Replay scanned entries into key_dir so that entries
  // on disk but not yet in EngineState become visible. The file is sealed
  // and none takes its place: the next write creates one, as after an open.
  t.apply_resume(t.active_file_id(), committed, valid_offset);
  t.apply_seal_active_file(std::move(read_only_old));
  // Every entry replayed was read after rewrite_durably synced it.
  t.apply_sync(t.next_seq() > 0 ? t.next_seq() - 1 : 0);
}

void DB::resume() {
  if (auto s = load_state(); s->closed) {
    throw DbClosed{};
  } else if (!refused(*s)) {
    return;
  }

  WriteBarrier barrier{*this};
  auto current = load_state_for_write();
  if (current->closed) throw DbClosed{};
  if (!refused(*current)) return;  // re-check under lock

  // The failed flush left one or two heads derived from the published
  // state alive in head_. The key directory derives a version only from
  // the end of its chain, so drop them now — ~FlushRole would only do it at
  // the end of the barrier — and the resumed state is derived from the
  // published one with those heads already reclaimed.
  store_head(current);
  // Writers preparing their write paths hold the head they loaded outside
  // write_mu_, so a head built on the failed flush can outlive the store
  // above for the length of one prepare, and until it is gone the published
  // state cannot be derived from. Wait for them however long they take:
  // writers are refused at entry while the engine is degraded, so no new
  // holder appears, and each lets go without resume(), write_mu_ or the
  // flush role (see "Holders of the head" in docs/bytecask_design.md).
  while (current->key_dir.has_successor())
    std::this_thread::sleep_for(std::chrono::microseconds{50});

  // resume() seals the active file like a rotation does.
  wait_for_hint_backlog();
  // Drain the hint worker before removing uncommitted files so no background
  // hint task is still reading or renaming hints for them.
  if (!uncommitted_files_.empty()) worker_.drain();

  auto t = current->transient();
  // None when the first write since the open or the last resume() could not
  // create it.
  if (t.has_active_file()) seal_recovered_active_file(t);
  cleanup_uncommitted_files(*current);
  t.apply_clear_degraded();
  auto resumed = std::move(t).persistent();
#ifdef BYTECASK_TESTING
  if (test_before_validate_) test_before_validate_(*resumed);
#endif
  validate_state_consistency(*resumed);
  store_state(current, std::move(resumed));
  if (pool_) pool_->set_active_file(BufferPool::kNoActiveFile);
  // The bookmarks of the file just cut all named durable units below the cut,
  // but a cache that rebuilds from a scan needs no argument to stay right.
  change_index_->clear();
  // Writers appended since the failed flush have all been told; new ones
  // start clean.
  std::lock_guard<std::mutex> lk{durable_mu_};
  flush_error_ = nullptr;
  write_fault_.store(false, std::memory_order_release);
}

} // namespace bytecask

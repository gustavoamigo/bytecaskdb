// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — offline log rewind: DB::truncate_after

module;
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>
#ifdef BYTECASK_TESTING
#include "fault_injector.h"
#endif

module bytecask;

namespace bytecask {

namespace {

struct TruncateFileSummary {
  std::filesystem::path data_path;
  std::filesystem::path hint_path;
  std::uint64_t vacuum_floor{0};
  std::uint64_t min_sequence{0};
  std::uint64_t max_sequence{0};
  std::vector<ChangeMarker> markers;
};

// Finds the first pair of files with overlapping [min_sequence, max_sequence]
// intervals (ignoring 0-entry files whose min_sequence == 0).
auto find_summary_overlap(const std::vector<TruncateFileSummary> &summaries)
    -> std::optional<std::pair<std::size_t, std::size_t>> {
  std::vector<SequenceInterval> ranges;
  ranges.reserve(summaries.size());
  for (std::size_t i = 0; i < summaries.size(); ++i) {
    if (summaries[i].min_sequence > 0) {
      ranges.push_back(
          {summaries[i].min_sequence, summaries[i].max_sequence, i});
    }
  }
  return find_overlapping_intervals(std::move(ranges));
}

} // namespace

auto DB::truncate_after(const std::filesystem::path &dir,
                        std::uint64_t sequence, ChangeMarker marker) -> bool {
  // Exclusive non-blocking lock on dir/.lock without creating dir.
  // Throws std::system_error if dir is missing or a DB is currently open.
  const auto lock = DirLock::acquire(dir);

  // Pre-pass: resolve stale .tmp files, hintless files (durable rewrite, tail
  // cut, hint rebuild), damaged hints, and interrupted vacuums before reading
  // max_vacuum_floor, durable_seq, markers, and disjoint sequence intervals.
  std::vector<TruncateFileSummary> summaries;
  for (;;) {
    summaries.clear();
    // list_directory (not std::filesystem::directory_iterator) so allocation
    // failures throw std::bad_alloc instead of calling std::terminate (#598).
    auto entries = list_directory(dir);
    for (const auto &p : entries) {
      if (p.extension() == ".tmp" &&
          (p.stem().extension() == ".hint" ||
           p.stem().extension() == ".data")) {
        std::filesystem::remove(p);
      }
    }

    std::vector<std::filesystem::path> data_paths;
    for (auto &p : entries) {
      if (p.extension() == ".data") data_paths.push_back(std::move(p));
    }
    std::ranges::sort(data_paths);

    summaries.reserve(data_paths.size());
    for (const auto &p : data_paths) {
      const auto hint_path = dir / (p.stem().string() + ".hint");
      auto df = recovery_prepare_single_file(p, dir, data_paths,
                                             IoBackend::Pread, nullptr, nullptr);
      auto hint = open_hint_or_rebuild(df, hint_path);

      TruncateFileSummary s;
      s.data_path = p;
      s.hint_path = hint_path;
      s.vacuum_floor = df->vacuum_floor();

      auto scanner = hint.make_scanner();
      while (const auto he = scanner.next()) {
        if (s.min_sequence == 0 || he->sequence < s.min_sequence)
          s.min_sequence = he->sequence;
        s.max_sequence = std::max(s.max_sequence, he->sequence);
        if (he->entry_type == EntryType::ChangeMarker) {
          if (he->sequence == 0) {
            throw std::runtime_error{std::format(
                "DB::truncate_after: corrupt hint '{}' has change marker with "
                "sequence 0",
                hint_path.string())};
          }
          s.markers.push_back({he->sequence, he->marker_id});
        }
      }
      summaries.push_back(std::move(s));
    }

    const auto overlap = find_summary_overlap(summaries);
    if (!overlap) break;
    recovery_undo_interrupted_vacuum(summaries[overlap->first].data_path,
                                     summaries[overlap->second].data_path);
    // Persist the removal of the interrupted vacuum copy BEFORE any later
    // above-cut unlink of its source: otherwise a power cut could persist
    // unlink(source) while losing unlink(copy), resurrecting entries past the
    // cut and a higher vacuum_floor.
    sync_directory(dir, "io_dir_sync_truncate_undo_vacuum");
  }

  // Compute max_vacuum_floor, durable_seq, and sorted marker list.
  std::uint64_t max_vacuum_floor = 0;
  std::uint64_t max_entry_seq = 0;
  std::vector<ChangeMarker> all_markers;
  for (const auto &s : summaries) {
    max_vacuum_floor = std::max(max_vacuum_floor, s.vacuum_floor);
    max_entry_seq = std::max(max_entry_seq, s.max_sequence);
    all_markers.insert(all_markers.end(), s.markers.begin(), s.markers.end());
  }
  const auto durable_seq = std::max(max_entry_seq, max_vacuum_floor);
  std::ranges::sort(all_markers, {}, &ChangeMarker::since_sequence);

  // Refusal checks — zero log mutations before all pass.
  if (sequence < max_vacuum_floor) return false;
  if (sequence > durable_seq) return false;
  if (marker_at(&all_markers, sequence) != marker) return false;
  if (sequence == durable_seq) return true;  // no-op fast path

  // Partition files by mutually disjoint [min_sequence, max_sequence]
  // intervals (never by file_id or filename).
  // A file with min_sequence > sequence and vacuum_floor == 0 is unlinked;
  // one with min_sequence > sequence and vacuum_floor > 0 (e.g. a compacted
  // file whose retained tail starts above vacuum_floor <= sequence) is
  // truncated to its 20-byte V02 header instead of unlinked so
  // max_vacuum_floor remains durable and strictly monotonic.
  std::vector<TruncateFileSummary> above_cut;
  std::optional<TruncateFileSummary> spanning;
  bool exact_unit_end = false;
  for (const auto &s : summaries) {
    if (s.min_sequence > sequence) {
      above_cut.push_back(s);
    } else if (sequence == 0) {
      // The first branch excluded s.min_sequence > 0, and
      // sequence >= max_vacuum_floor guarantees s.vacuum_floor == 0 here.
      assert(s.min_sequence == 0 && s.vacuum_floor == 0);
      // Remove empty 0-entry active files when rewinding completely to 0.
      above_cut.push_back(s);
    } else if (s.min_sequence > 0 && sequence < s.max_sequence) {
      // The first branch excluded s.min_sequence > sequence, so
      // s.min_sequence <= sequence < s.max_sequence holds here.
      assert(s.min_sequence <= sequence);
      assert(!spanning.has_value());
      spanning = s;
    } else if (s.max_sequence == sequence) {
      exact_unit_end = true;
    }
  }

  // Validate commit-unit boundary BEFORE deleting or truncating anything.
  // Refusing a mid-batch sequence or a sequence strictly inside a gap (other
  // than sequence == 0 or sequence == max_vacuum_floor, both of which satisfy
  // sequence == max_vacuum_floor since sequence >= max_vacuum_floor) leaves
  // every file untouched and preserves unconditional idempotency.
  Offset cut_offset = kDataFileHeaderSize;
  if (spanning) {
    auto df = openUnregisteredDataFileForRead(spanning->data_path);
    bool in_batch = false;
    std::uint64_t batch_min = 0;
    for (const auto &[entry, entry_off] :
         scan_committed(*df, kDataFileHeaderSize, OnDamage::Throw)) {
      const auto entry_end =
          entry_off + entry_size(entry.key.size(), entry.value.size());
      if (entry.entry_type == EntryType::BulkBegin) {
        in_batch = true;
        batch_min = entry.sequence;
        continue;
      }
      if (entry.entry_type == EntryType::BulkEnd) {
        in_batch = false;
        const auto unit_min = batch_min;
        const auto unit_max = entry.sequence;
        if (unit_max <= sequence) {
          cut_offset = entry_end;
          if (unit_max == sequence) exact_unit_end = true;
        } else if (unit_min <= sequence) {
          // sequence falls strictly inside [BulkBegin, BulkEnd): refuse!
          return false;
        } else {
          break;
        }
        continue;
      }
      if (in_batch) continue;
      // Standalone commit unit [entry.sequence, entry.sequence].
      if (entry.sequence <= sequence) {
        cut_offset = entry_end;
        if (entry.sequence == sequence) exact_unit_end = true;
      } else {
        break;
      }
    }
  }
  if (!exact_unit_end && sequence != max_vacuum_floor) {
    return false;
  }

  // Mutate files above the cut in descending min_sequence order so a crash
  // mid-truncate always leaves a contiguous prefix of the log with no holes.
  std::ranges::sort(above_cut, [](const TruncateFileSummary &a,
                                  const TruncateFileSummary &b) {
    return std::tie(a.min_sequence, a.data_path) >
           std::tie(b.min_sequence, b.data_path);
  });
  auto truncate_file_and_rehint = [&](const TruncateFileSummary &f,
                                      Offset target_offset) {
#ifdef BYTECASK_TESTING
    FAULT_INJECTION(io_truncate_unlink_hint);
#endif
    std::filesystem::remove(f.hint_path);
    sync_directory(dir, "io_dir_sync_truncate_hint");
    truncate_durably(f.data_path, target_offset);
    auto truncated_df = openUnregisteredDataFileForRead(f.data_path);
    flush_hints_for(truncated_df, dir);
  };
  for (const auto &f : above_cut) {
    if (f.vacuum_floor > 0) {
      truncate_file_and_rehint(f, kDataFileHeaderSize);
      continue;
    }
    std::filesystem::remove(f.hint_path);
#ifdef BYTECASK_TESTING
    FAULT_INJECTION(io_truncate_unlink_file);
#endif
    std::filesystem::remove(f.data_path);
    sync_directory(dir, "io_dir_sync_truncate_delete");
  }

  // Truncate the spanning file: unlink its stale .hint and sync the directory
  // FIRST (so a power cut can never keep the truncated .data with the stale
  // .hint), then ftruncate + fdatasync, then regenerate its .hint.
  if (spanning) {
    truncate_file_and_rehint(*spanning, cut_offset);
  }

  return true;
}

} // namespace bytecask

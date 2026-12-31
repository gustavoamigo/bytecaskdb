// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — replication: mode changes, manifests, changes_since and ingest

module;
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <iterator>
#include <memory>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <system_error>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

module bytecask;

namespace bytecask {

// 64 random bits, from the entropy source, like the file stem's salt.
auto random_marker_id() -> std::uint64_t {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
  // TLS: process — an entropy source; no DB data.
  static thread_local std::random_device rd;
#pragma clang diagnostic pop
  return (static_cast<std::uint64_t>(rd()) << 32) | rd();
}

void DB::append_promotion_marker(
    TransientEngineState &t,
    const std::shared_ptr<const EngineState> &current) {
  const ChangeMarker marker{t.next_seq(), random_marker_id()};
  auto &file = t.active_file();
  try {
    std::ignore =
        file.append_entry(marker.since_sequence, EntryType::ChangeMarker, {},
                          encode_marker_id(marker.id));
  } catch (...) {
    // No fdatasync: a failed one would hide its error from the next
    // (#955, see execute_group).
    const auto ex = std::current_exception();
    counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
    degrade_from(current, "set_mode(Leader) marker append IO error: call "
                          "resume() to recover.");
    std::rethrow_exception(ex);
  }
  // From here the marker is in the file. A failure that left the engine
  // healthy would have the next marker appended under the same sequence, so
  // writes are refused until resume() reconciles the file, as after any
  // append (#364).
  try {
    t.apply_change_marker(marker.since_sequence, marker.id);
  } catch (...) {
    refuse_writes();
    throw;
  }
  counters_.bytes_written.fetch_add(
      static_cast<std::int64_t>(change_marker_size(EntryType::ChangeMarker)),
      std::memory_order_relaxed);
  // A marker removes nothing: told to the delete log, its sequence is no gap
  // there, and a plan read just below it can still be checked.
  deletes_.record(t.staged_removals(), marker.since_sequence,
                  marker.since_sequence);
}

void DB::open_active_file() {
  const auto current = load_state_for_write();
  if (current->active_file_id) return;
  auto id = reserve_file_id();
  std::shared_ptr<WritableDataFile> file;
  try {
    file = create_active_file(std::move(id), "io_dir_sync_open");
  } catch (...) {
    counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
    degrade_from(current, "the active file could not be created: call "
                          "resume() to recover.");
    throw;
  }
  // Once the file exists on disk, a failure before it is published leaves an
  // uncommitted file behind, and once published a leader's next group takes
  // its marker for written, so any failure refuses writes: resume() removes
  // or seals it, and the next write starts over.
  try {
    auto t = current->transient();
    const auto serial = file->serial();
    t.apply_open_active_file(std::move(file));
    const auto opened = std::move(t).persistent();
    store_state(current, opened);
    prune_committed_files(*load_state());
    if (pool_) pool_->set_active_file(serial);
    counters_.files_opened.fetch_add(1, std::memory_order_relaxed);
  } catch (...) {
    refuse_writes();
    throw;
  }
}

void DB::set_mode(Mode mode) {
  WriteBarrier barrier{*this};
  auto current = load_state_for_write();
  if (current->closed) throw DbClosed{};
  if (mode == current->mode) return;
  // A leader stepping down makes every write it acknowledged durable, and
  // so shippable: changes_since stops at durable_sequence, and a sync=false
  // write left above it would never reach the next leader, which then
  // reuses its sequence. Only a leader can hold such a write: ingest syncs
  // before it publishes.
  if (mode == Mode::Follower) {
    auto t = current->transient();
    const auto last_seq = t.next_seq() > 0 ? t.next_seq() - 1 : 0;
    if (!refused(*current) && t.durable_seq() < last_seq) {
      sync_active_file(t, current, "set_mode(Follower)");
    }
    t.apply_set_mode(mode);
    store_state(current, std::move(t).persistent());
  } else {
    // A promotion. The marker names the history from here on, so it has to
    // be on disk before any write of the new leader is, and the mode must
    // not change without it: a degraded engine cannot write it and stays a
    // follower (#397).
    if (refused(*current)) throw DbDegraded{degraded_reason()};
    assert(current->next_seq == current->durable_seq + 1);
    const auto seq = current->next_seq;
    // The marker is a write: past the last packable sequence it is refused
    // as a write is, and the engine stays a healthy follower.
    if (seq > KeyDirEntry::kMaxSequence) {
      throw std::runtime_error{std::format(
          "sequence space exhausted: a promotion needs sequence {}, past the "
          "limit of {}",
          seq, KeyDirEntry::kMaxSequence)};
    }
    open_active_file();
    current = load_state_for_write();
    auto t = current->transient();
    append_promotion_marker(t, current);
    // From here a failure that no handler degrades for refuses writes, as
    // append_promotion_marker's own do: the marker is in the file.
    try {
      // On failure the marker stays unpublished, in the file, where resume()
      // finds it if it can be read back.
      sync_active_file(t, current, "set_mode(Leader)");
      if (t.is_rotation_needed(rotation_threshold_) &&
          file_ids_left() > 0) {
        PreparedRotation rotation;
        try {
          rotation = prepare_rotation(t);
        } catch (...) {
          counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
          degrade_transient(t, current,
                            "set_mode(Leader) rotation file creation failed: "
                            "call resume().");
          throw;
        }
        finish_rotation(t, std::move(rotation));
      }
      t.apply_set_mode(mode);
      store_state(current, std::move(t).persistent());
      prune_committed_files(*load_state());
    } catch (...) {
      refuse_writes();
      throw;
    }
  }
}

void DB::seal_for_manifest(const std::shared_ptr<const EngineState> &current) {
  auto t = current->transient();

  // Make every entry durable before sealing. A failure degrades: the pages
  // it left clean are written by no later fdatasync (#231, #281).
  sync_active_file(t, current, "create_manifest");

  // Seal active file, dispatch hint generation, open new active.
  PreparedRotation rotation;
  try {
    rotation = prepare_rotation(t);
  } catch (...) {
    counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
    degrade_transient(t, current,
                      "create_manifest rotation failed: active file is "
                      "sealed but new file could not be created. Call "
                      "resume() to recover.");
    throw;
  }
  try {
    finish_rotation(t, std::move(rotation));
    store_state(current, std::move(t).persistent());
    prune_committed_files(*load_state());
  } catch (...) {
    // The active file is sealed on disk and t half rotated (or store_state
    // failed after the next file was created): refused, so nothing is
    // appended to the sealed file and resume() cleans up the uncommitted file.
    refuse_writes();
    throw;
  }
}

auto DB::create_manifest() -> FileManifest {
  std::shared_ptr<const EngineState> manifest_state;
  std::uint64_t through_seq;
  {
    WriteBarrier barrier{*this};

    auto current = load_state_for_write();
    if (current->closed) throw DbClosed{};
    if (refused(*current)) throw DbDegraded{degraded_reason()};

    through_seq = current->next_seq > 0 ? current->next_seq - 1 : 0;
    // Without an active file every file is sealed, and everything in them is
    // durable: nothing was written since the open or the last resume().
    if (current->active_file_id) seal_for_manifest(current);

    // Capture the published state under write_mu_ and the flush role —
    // nothing can be appended or published in between, so the snapshot
    // has no entries beyond through_sequence.
    manifest_state = load_state();
  }

  // Wait for all background hint generation to complete.
  worker_.drain();

  // Build manifest from sealed files, in log order: files hold disjoint
  // sequence ranges, so by first sequence. Ids are reused, and a name orders
  // files only to the second. A file holding no sequenced entry (min_sequence
  // 0, such as an empty active file resume() seals) has no place in the log
  // and comes first, by name so the order is deterministic.
  std::vector<std::pair<std::uint64_t, FileInfo>> ordered;
  for (const auto [file_id, file_ptr] : manifest_state->files) {
    if (file_id == manifest_state->active_file_id) continue;
    if (manifest_state->is_vacuum_copy(file_id)) continue;
    const auto stats = manifest_state->file_stats.get(file_id);
    if (!stats)
      throw std::logic_error{std::format(
          "create_manifest: file id {} has no file_stats", file_id)};
    const auto data_path = file_ptr->path();
    const auto stem = data_path.stem().string();
    ordered.push_back({stats->min_sequence,
                       {file_id, data_path, dir_ / (stem + ".hint")}});
  }
  std::ranges::sort(ordered, {}, [](const auto &e) {
    return std::tie(e.first, e.second.data_path);
  });
  std::vector<FileInfo> files;
  files.reserve(ordered.size());
  for (auto &[_, info] : ordered) files.push_back(std::move(info));

  return FileManifest{Snapshot{manifest_state, size_limits_}, std::move(files), through_seq};
}

// DB::markers (online) — lock-free read of published change_markers.
auto DB::markers() const -> std::vector<ChangeMarker> {
  const auto guard = load_state_for_read();
  if (const auto *ms = guard->change_markers.get()) return *ms;
  return {};
}

// DB::markers (offline) — strictly read-only inspection of a closed directory.
auto DB::markers(const std::filesystem::path &dir)
    -> std::vector<ChangeMarker> {
  // Non-mutating lock check: if .lock exists, acquire LOCK_SH | LOCK_NB so we
  // fail with EWOULDBLOCK if a live DB holds LOCK_EX; if absent, create nothing.
  struct ScopedLockFd {
    int fd{-1};
    ScopedLockFd() = default;
    ~ScopedLockFd() {
      if (fd != -1) ::close(fd);
    }
    ScopedLockFd(const ScopedLockFd &) = delete;
    auto operator=(const ScopedLockFd &) -> ScopedLockFd & = delete;
  };
  ScopedLockFd lock_fd;
  const auto lock_path = dir / ".lock";
  const int fd = ::open(lock_path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd != -1) {
    lock_fd.fd = fd;
    if (::flock(lock_fd.fd, LOCK_SH | LOCK_NB) == -1) {
      const auto err = errno;
      throw std::system_error{
          err, std::generic_category(),
          std::format("DB::markers: directory '{}' is locked by another process",
                      dir.string())};
    }
  } else if (errno != ENOENT) {
    throw std::system_error{
        errno, std::generic_category(),
        std::format("DB::markers: cannot open lock file '{}'",
                    lock_path.string())};
  }

  // Never std::filesystem::directory_iterator (#598). Ignores .data.tmp and
  // .hint.tmp without removing them.
  auto entries = list_directory(dir);
  std::vector<std::filesystem::path> data_paths;
  for (auto &p : entries) {
    if (p.extension() == ".data") data_paths.push_back(std::move(p));
  }
  std::ranges::sort(data_paths);

  struct FoundMarker {
    ChangeMarker marker;
    const std::filesystem::path *file;
  };
  std::vector<FoundMarker> all_markers;
  std::vector<ChangeMarker> file_markers;
  const auto scan_data_file = [&](const std::filesystem::path &path,
                                  OnDamage on_damage, bool check_tail) {
    file_markers.clear();
    if (check_tail) {
      const auto prefix = read_raw_header_prefix(path);
      if (!try_parse_data_file_header(prefix)) {
        recovery_check_torn_header(path, data_paths);
        return;
      }
    }
    const auto f = openUnregisteredDataFileForRead(path);
    auto committed = scan_committed(*f, kDataFileHeaderSize, on_damage);
    auto it = committed.begin();
    for (; it != std::default_sentinel; ++it) {
      const auto &[entry, off] = *it;
      if (entry.entry_type == EntryType::ChangeMarker) {
        file_markers.push_back({entry.sequence, decode_marker_id(entry.value)});
      }
    }
    if (check_tail) {
      recovery_check_tail(*f, it.committed_offset(), data_paths);
    }
  };

  for (const auto &p : data_paths) {
    check_data_file_version_suffix(p);
    file_markers.clear();
    const auto hint_path = dir / (p.stem().string() + ".hint");
    if (std::filesystem::exists(hint_path)) {
      try {
        auto hint = HintFile::OpenForRead(hint_path);
        auto scanner = hint.make_scanner();
        auto done = false;
        while (!done) {
          const auto he = scanner.next();
          if (!he) break;
          switch (he->entry_type) {
          case EntryType::ChangeMarker:
            if (he->sequence == 0) {
              throw std::runtime_error{std::format(
                  "DB::markers: corrupt hint '{}' has change marker with "
                  "sequence 0",
                  hint_path.string())};
            }
            file_markers.push_back({he->sequence, he->marker_id});
            break;
          case EntryType::BulkBegin:
          case EntryType::BulkEnd:
          case EntryType::RangeDel:
            break;
          case EntryType::Put:
          case EntryType::Delete:
            // Sorted key run starts here; all ChangeMarkers sit ahead of it.
            done = true;
            break;
          }
        }
      } catch (const std::exception &e) {
        if (!is_file_damage(e)) throw;
        scan_data_file(p, OnDamage::Throw, /*check_tail=*/false);
      }
    } else {
      scan_data_file(p, OnDamage::Stop, /*check_tail=*/true);
    }
    for (const auto &m : file_markers) all_markers.push_back({m, &p});
  }

  std::ranges::sort(all_markers, {}, [](const FoundMarker &fm) {
    return std::tie(fm.marker.since_sequence, fm.marker.id);
  });
  std::vector<ChangeMarker> deduped;
  deduped.reserve(all_markers.size());
  const std::filesystem::path *prev_file = nullptr;
  for (const auto &found : all_markers) {
    const auto &m = found.marker;
    if (!deduped.empty() && deduped.back().since_sequence == m.since_sequence) {
      if (deduped.back().id != m.id) {
        throw std::runtime_error{std::format(
            "DB::markers: corrupt database — conflicting change markers at "
            "sequence {} ({:#x} vs {:#x})",
            m.since_sequence, deduped.back().id, m.id)};
      }
      // Identical (since_sequence, id) is valid only for an interrupted
      // vacuum pair where one file is a compacted copy of the other.
      if (prev_file == found.file) {
        throw std::runtime_error{std::format(
            "DB::markers: corrupt database — duplicate change marker at "
            "sequence {} in '{}'",
            m.since_sequence, found.file->string())};
      }
      const auto a_smaller = std::filesystem::file_size(*prev_file) <=
                             std::filesystem::file_size(*found.file);
      const auto &copy = a_smaller ? *prev_file : *found.file;
      const auto &source = a_smaller ? *found.file : *prev_file;
      if (!is_compaction_of(copy, source)) {
        throw std::runtime_error{std::format(
            "DB::markers: corrupt database — data files '{}' and '{}' hold "
            "duplicate change marker at sequence {}, and neither is a "
            "compacted copy of the other",
            prev_file->string(), found.file->string(), m.since_sequence)};
      }
      continue;
    }
    deduped.push_back(m);
    prev_file = found.file;
  }
  return deduped;
}

// DB::changes_since implementation
auto DB::changes_since(const Snapshot& snap, std::uint64_t from_sequence,
                       std::size_t max_bytes) const -> ChangeBatch {
  if (load_state()->closed) throw DbClosed{};
  auto state = snap.state();
  ChangeHeader header{state->marker_at(from_sequence), from_sequence};
  auto begin = ChangeIterator{state, change_index_, from_sequence,
                              state->durable_seq, max_bytes};
  return {header, {std::move(begin), std::default_sentinel}};
}

auto DB::ingest_chunk(std::span<const DataEntryView> entries,
                      std::uint64_t file_size) const -> IngestChunk {
  const auto entry_limit = std::min<std::uint64_t>(
      rotation_threshold_, kMaxFileBytes - kDataFileHeaderSize);
  auto in_batch = false;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    file_size += entry_size(entries[i].key.size(), entries[i].value.size());
    if (entries[i].entry_type == EntryType::BulkBegin) in_batch = true;
    else if (entries[i].entry_type == EntryType::BulkEnd) in_batch = false;

    const auto entry_bytes =
        file_size > kDataFileHeaderSize ? file_size - kDataFileHeaderSize : 0;
    if (!in_batch && entry_bytes >= entry_limit && i + 1 < entries.size()) {
      return {.end = i + 1, .needs_rotation = true, .end_size = file_size};
    }
  }
  return {.end = entries.size(), .needs_rotation = false,
          .end_size = file_size};
}

// Seals ingest's active file once what it holds is synced, and opens the
// next. Its failures degrade from `current`, the state before the slice.
void DB::ingest_rotate(TransientEngineState &t,
                       const std::shared_ptr<const EngineState> &current) {
  try {
    t.active_file().sync();
    t.apply_sync(t.next_seq() - 1);
  } catch (...) {
    counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
    degrade_from(current,
                 "ingest rotation fdatasync failed: call resume() to recover.");
    throw;
  }
  PreparedRotation rotation;
  try {
    rotation = prepare_rotation(t);
  } catch (...) {
    counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
    degrade_from(current,
                 "ingest post-rotation file creation failed: call resume().");
    throw;
  }
  finish_rotation(t, std::move(rotation));
}

void DB::ingest(const ChangeHeader &header,
                std::span<const DataEntryView> entries,
                std::uint64_t min_snapshot_seq,
                std::vector<Snapshot> *boundary_snaps) {
  if (auto s = load_state(); !s->is_ingestion_allowed()) {
    if (s->closed) throw DbClosed{};
    if (s->degraded) throw DbDegraded{s->degraded_reason};
    throw std::logic_error{"ingest rejected: engine is not in follower mode"};
  }
  if (write_fault_.load(std::memory_order_acquire))
    throw DbDegraded{kWriteFaultReason};

  // An atomic batch is written to one file like a plan, so it is held to the
  // same byte limit; with it every entry's offset fits the packed field.
  std::uint64_t batch_bytes = 0;
  auto in_batch = false;
  auto previous = header.from_sequence;
  for (const auto &e : entries) {
    if (e.sequence <= previous) {
      throw std::invalid_argument{std::format(
          "ingest: sequence {} after {}: a slice is strictly increasing "
          "above its header's from_sequence",
          e.sequence, previous)};
    }
    previous = e.sequence;
    // A type byte outside the enum would be appended as given and read back
    // as damage, cutting the follower's newest file at the next open.
    if (!is_known_entry_type(e.entry_type)) {
      throw std::invalid_argument{std::format(
          "ingest: unknown entry type {}",
          static_cast<unsigned>(e.entry_type))};
    }
    if (e.entry_type == EntryType::ChangeMarker) {
      // A marker is a unit of its own, and its value is its id.
      if (in_batch || !e.key.empty() ||
          e.value.size() != kChangeMarkerIdBytes) {
        throw std::invalid_argument{
            "ingest: a change marker inside an atomic batch, or malformed"};
      }
    }
    check_key_size(e.key.size(), size_limits_.max_key_bytes);
    if (e.entry_type == EntryType::Put) {
      check_value_size(e.value.size(), size_limits_.max_value_bytes);
    }
    if (e.sequence > KeyDirEntry::kMaxSequence) {
      throw std::invalid_argument{std::format(
          "ingest: sequence {} exceeds the limit of {}", e.sequence,
          KeyDirEntry::kMaxSequence)};
    }
    // A batch is whole or nothing: a BulkBegin inside one, or a BulkEnd
    // with none open, is a slice cut inside a batch somewhere else.
    if (e.entry_type == EntryType::BulkBegin) {
      if (in_batch) {
        throw std::invalid_argument{
            "ingest: a BulkBegin inside an atomic batch"};
      }
      in_batch = true;
      batch_bytes = 0;
    }
    if (e.entry_type == EntryType::BulkEnd && !in_batch) {
      throw std::invalid_argument{
          "ingest: a BulkEnd with no atomic batch open"};
    }
    if (in_batch) {
      batch_bytes += entry_size(e.key.size(), e.value.size());
      if (batch_bytes > max_batch_bytes()) {
        throw std::invalid_argument{std::format(
            "ingest: atomic batch exceeds the limit of {} bytes",
            max_batch_bytes())};
      }
    }
    if (e.entry_type == EntryType::BulkEnd) in_batch = false;
  }
  // A slice published as given would expose half a batch, and a rotation
  // after it would seal the BulkBegin into a file with no BulkEnd: recovery
  // then drops entries this follower acknowledged and synced (#188).
  if (in_batch) {
    throw std::invalid_argument{
        "ingest: the slice ends inside an atomic batch; cut slices after a "
        "BulkEnd or a standalone entry"};
  }

  WriteBarrier barrier{*this};

  auto current = load_state_for_write();
  if (!current->is_ingestion_allowed()) {
    if (current->closed) throw DbClosed{};
    if (refused(*current)) throw DbDegraded{degraded_reason()};
    throw std::logic_error{"ingest rejected: engine is not in follower mode"};
  }

  // The slice must continue this node's own history (#397). With P the
  // position and X the lower of P and the slice's last sequence: a slice
  // that starts past P has a hole before it, and the source's marker at X
  // must be this node's, or the two histories diverged at a promotion. X
  // stops at the slice's last sequence because the slice says nothing past
  // it, and at P because the slice is skipped as duplicates up to there.
  // An empty slice compares at from_sequence, which is how a node ahead of
  // its source on another history is found out.
  const auto position = current->durable_seq;
  if (header.from_sequence > position) {
    throw std::invalid_argument{std::format(
        "ingest: the slice starts at {}, past this node's durable sequence "
        "{}: a gap",
        header.from_sequence, position)};
  }
  const auto last =
      entries.empty() ? header.from_sequence : entries.back().sequence;
  const auto at = std::min(position, last);
  auto source = header.marker;
  for (const auto &e : entries) {
    if (e.sequence > at) break;
    if (e.entry_type == EntryType::ChangeMarker)
      source = {e.sequence, decode_marker_id(e.value)};
  }
  if (const auto mine = current->marker_at(at); source != mine) {
    throw DbChangeMarkerMismatch{std::format(
        "ingest: at sequence {} the source's history is marker {{{}, {:#x}}} "
        "and this node's is {{{}, {:#x}}}: they diverged at a promotion; "
        "re-bootstrap this node",
        at, source.since_sequence, source.id, mine.since_sequence, mine.id)};
  }

  // Filter: skip already-ingested entries (idempotency).
  auto remaining = entries;
  while (!remaining.empty() &&
         remaining.front().sequence <= current->durable_seq) {
    remaining = remaining.subspan(1);
  }
  if (remaining.empty()) {
    if (boundary_snaps != nullptr) boundary_snaps->clear();
    return;
  }

  // Every file the slice will need is counted before anything is written:
  // a rotation that finds no id would fail after its file was sealed.
  {
    // The active file itself, when open_active_file has yet to create it.
    std::uint32_t files = current->active_file_id ? 0 : 1;
    auto size = current->active_file_id
                    ? static_cast<std::uint64_t>(current->active_file().size())
                    : std::uint64_t{kDataFileHeaderSize};
    for (auto rest = remaining; !rest.empty();) {
      const auto chunk = ingest_chunk(rest, size);
      if (chunk.needs_rotation) {
        ++files;
        size = kDataFileHeaderSize;
      } else {
        size = chunk.end_size;
      }
      rest = rest.subspan(chunk.end);
    }
    const auto entry_limit = std::min<std::uint64_t>(
        rotation_threshold_, kMaxFileBytes - kDataFileHeaderSize);
    if (size >= kDataFileHeaderSize + entry_limit) ++files;
    if (files > file_ids_left()) throw file_ids_exhausted();
  }
  open_active_file();
  current = load_state_for_write();
  const auto slice_last_seq = remaining.back().sequence;
  const bool want_intermediates =
      boundary_snaps != nullptr && min_snapshot_seq < slice_last_seq;
  // Declared BEFORE t so exception unwinding destroys t first, retracting
  // VersionChain cleanly back to current before captured states are released.
  std::vector<std::shared_ptr<EngineState>> captured;
  auto t = current->transient();

  // Chunk-and-rotate loop: write entries in chunks, rotating between chunks
  // at safe boundaries (never inside BulkBegin..BulkEnd).
  // Once a chunk is in the file, a throw that no handler below degraded
  // for — an allocation, typically — leaves bytes nothing published, and
  // writes are refused until resume() reconciles them. Every I/O handler
  // degrades from `current`, not from t: t holds the chunks applied so far,
  // and a thrown slice is unseen until resume().
  auto appended = false;
  try {
    while (!remaining.empty()) {
      auto &file = t.active_file();

      const auto next =
          ingest_chunk(remaining, static_cast<std::uint64_t>(file.size()));
      const auto chunk_end = next.end;
      const auto needs_rotation = next.needs_rotation;

      auto chunk = remaining.subspan(0, chunk_end);

      // Phase 1: compute offsets, apply in-memory state.
      auto file_offset = static_cast<std::uint64_t>(file.size());
      std::vector<std::uint64_t> offsets(chunk.size());
      for (std::size_t i = 0; i < chunk.size(); ++i) {
        offsets[i] = file_offset;
        file_offset += entry_size(chunk[i].key.size(), chunk[i].value.size());
      }

      if (!want_intermediates) {
        t.apply_ingest(chunk, offsets);
      } else {
        std::size_t applied_from = 0;
        auto unit_in_batch = false;
        for (std::size_t i = 0; i < chunk.size(); ++i) {
          const auto type = chunk[i].entry_type;
          if (type == EntryType::BulkBegin) {
            unit_in_batch = true;
            continue;
          }
          if (type == EntryType::BulkEnd) {
            unit_in_batch = false;
          } else if (unit_in_batch) {
            continue;
          }
          const auto u_seq = chunk[i].sequence;
          if (u_seq >= min_snapshot_seq && u_seq < slice_last_seq) {
            const auto len = i + 1 - applied_from;
            t.apply_ingest(chunk.subspan(applied_from, len),
                           std::span{offsets}.subspan(applied_from, len));
            applied_from = i + 1;
            // Preserve pending_ across intermediate freezes: chunk bytes have
            // not reached the file yet, so later units in this chunk need
            // pending_ to resolve keys written by earlier units.
            auto pending = std::move(t.pending_);
            auto s = std::move(t).persistent();
            captured.push_back(s);
            t = s->transient();
            t.pending_ = std::move(pending);
          }
        }
        if (applied_from < chunk.size()) {
          const auto len = chunk.size() - applied_from;
          t.apply_ingest(chunk.subspan(applied_from, len),
                         std::span{offsets}.subspan(applied_from, len));
        }
      }

      // Phase 2: writev chunk to active file.
      std::vector<std::uint64_t> io_offsets(chunk.size());
      try {
        file.append_entries(chunk, io_offsets, scratch_bytes_);
      } catch (...) {
        // No fdatasync: a failed one would hide its error from the next
        // (#955, see execute_group).
        auto ex = std::current_exception();
        counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
        degrade_from(current,
                     "ingest append IO error: call resume() to recover.");
        std::rethrow_exception(ex);
      }
      appended = true;
      t.pending_.clear();

      // Phase 3: if rotation needed, sync before sealing.
      if (needs_rotation) ingest_rotate(t, current);

      remaining = remaining.subspan(chunk_end);
    }

    // Post-loop rotation: if the last chunk pushed the active file past the
    // threshold, rotate now so the invariant (active file <= threshold) holds.
    if (t.is_rotation_needed(rotation_threshold_)) ingest_rotate(t, current);

    // Final sync: ensure last chunk is durable before publishing.
    try {
      t.active_file().sync();
      t.apply_sync(t.next_seq() - 1);
    } catch (...) {
      counters_.io_errors.fetch_add(1, std::memory_order_relaxed);
      degrade_from(current, "ingest fdatasync failed: call resume() to recover.");
      throw;
    }

    assert(t.active_file().size() <=
           kDataFileHeaderSize +
               std::min<std::uint64_t>(rotation_threshold_,
                                       kMaxFileBytes - kDataFileHeaderSize));
    if (boundary_snaps != nullptr) {
      auto final_state = std::move(t).persistent();
      for (auto &s : captured) s->durable_seq = s->next_seq - 1;
      std::vector<Snapshot> out;
      out.reserve(captured.size() + 1);
      for (auto &s : captured)
        out.push_back(Snapshot{std::move(s), size_limits_});
      out.push_back(Snapshot{final_state, size_limits_});
      store_state(current, std::move(final_state));
      prune_committed_files(*load_state());
      *boundary_snaps = std::move(out);
    } else {
      store_state(current, std::move(t).persistent());
      prune_committed_files(*load_state());
    }
  } catch (...) {
    if (appended) refuse_writes();
    throw;
  }
}

} // namespace bytecask

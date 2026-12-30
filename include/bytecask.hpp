// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// bytecask.hpp — public C++ header for ByteCaskDB.
//
// Exposes the full ByteCaskDB API using the PIMPL idiom so callers do not
// need to import the C++23 module or depend on any internal headers.
//
// All types — plain structs, enums, and PIMPL wrapper classes — live in
// namespace bytecask::internal. When included normally (not by the
// implementation file that imports the module), matching aliases in namespace
// bytecask are also defined so callers can write bytecask::DB,
// bytecask::WriteOptions, etc.
//
// The implementation file (bytecaskdb/bytecask_hpp.cpp) defines
// BYTECASK_HPP_IMPL_MODE before including this header to suppress the
// bytecask-namespace aliases that would conflict with the module-imported types.
// All plain types and PIMPL classes remain visible regardless of that flag.

#pragma once

// bytecask_hpp.cpp includes all std headers before `import bytecask;` to avoid
// an LLVM 22+ hard error (see that file for the full explanation), then defines
// this macro so we don't re-include headers that are already in scope.
#ifndef BYTECASK_HPP_NO_STD_INCLUDES
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#endif // BYTECASK_HPP_NO_STD_INCLUDES

// ---------------------------------------------------------------------------
// bytecask::internal namespace — all public types, always defined.
//
// Plain types (Bytes, WriteOptions, …) live here unconditionally so that
// PIMPL method signatures are always resolved against header-defined types,
// never against module-imported types. This prevents C++23 module-attachment
// differences from causing symbol-name mismatches at link time.
// ---------------------------------------------------------------------------

namespace bytecask::internal {

// ---------------------------------------------------------------------------
// Plain types — identical in layout and semantics to the module exports.
// ---------------------------------------------------------------------------

using Bytes     = std::vector<std::byte>;
using BytesView = std::span<const std::byte>;

enum class Mode { Leader, Follower };

// Mirrors bytecask::IoBackend. Selects how data files are read; the choice
// applies to sealed files, the writable active file being identical for
// Pread and BufferPool.
enum class IoBackend { Pread, Mmap, BufferPool };

// Mirrors bytecask::BufferPoolOptions.
struct BufferPoolOptions {
  std::size_t capacity_bytes{0};
  bool direct_io{true};
};

enum class EntryType : std::uint8_t {
  Put       = 0x01,
  Delete    = 0x02,
  BulkBegin = 0x03,
  BulkEnd   = 0x04,
  RangeDel  = 0x05,
  // A promotion, or a leader's first write after an open or a resume(): key
  // empty, value = the marker's 8-byte id.
  ChangeMarker = 0x06,
};

// The identity of a history from a promotion, or from a leader's first write
// after an open or a resume(), on: the ChangeMarker entry's own sequence and
// a random id. A node's marker at a sequence is its last
// marker at or below it, kOriginMarker if it holds none. Two nodes with the
// same marker at a sequence hold the same history up to it.
struct ChangeMarker {
  std::uint64_t since_sequence{0};
  std::uint64_t id{0};
  friend auto operator==(const ChangeMarker&, const ChangeMarker&) noexcept
      -> bool = default;
};

// The history before any marker: the marker at every position of a
// database that holds none, such as a follower that has not yet ingested its
// leader's first marker.
inline constexpr ChangeMarker kOriginMarker{};

// Where a slice of a history starts: the source's marker at from_sequence,
// and from_sequence. The slice holds the source's entries above it, in order.
struct ChangeHeader {
  ChangeMarker marker{};
  std::uint64_t from_sequence{0};
};

// changes_since's max_bytes meaning no cut.
inline constexpr std::size_t kUnlimitedBytes =
    std::numeric_limits<std::size_t>::max();

struct WriteOptions {
  bool sync{true};
  bool solo{false};
};

// Outcome of a committed write. sequence is the highest sequence assigned to
// the write (for a multi-op batch this is the BulkEnd marker's sequence). A
// reader whose durable_sequence() >= sequence is guaranteed to see every
// entry of this write.
struct CommitResult {
  // Highest sequence assigned to this write. 0 means nothing was written.
  std::uint64_t sequence{0};

  // True if fdatasync confirmed durability of this write before return.
  bool durable{false};
};

// Why DB::apply_batch refused a plan. Nothing was written either way.
enum class PlanRefusal {
  // A guard failed, or a key the plan writes changed since its snapshot
  // or read sequence. Retry from a fresh snapshot.
  Conflict,
  // The plan's base (Snapshot or read point) cannot be checked here: read on
  // another history (before a crash, across a failover), past the latest
  // sequence, or — for a read point — needing deletes the engine no longer
  // tracks (from before a reopen, an ingest or a failed append resume()
  // replayed, or more than Options::max_delete_log_bytes holds).
  // Take a fresh snapshot.
  TooOld,
};

// What DB::apply_batch returns: the CommitResult, or why the plan was
// refused. Shaped like std::expected<CommitResult, PlanRefusal>, which this
// header cannot use: it stays C++20 for callers such as the MariaDB plugin.
class ApplyResult {
public:
  ApplyResult(CommitResult result) noexcept : result_{result} {}  // NOLINT(google-explicit-constructor)
  ApplyResult(PlanRefusal refusal) noexcept : refusal_{refusal} {}  // NOLINT(google-explicit-constructor)

  [[nodiscard]] auto has_value() const noexcept -> bool { return !refusal_; }
  explicit operator bool() const noexcept { return has_value(); }
  // On a refusal: {sequence = 0, durable = false}, nothing written.
  auto operator*() const noexcept -> const CommitResult& { return result_; }
  auto operator->() const noexcept -> const CommitResult* { return &result_; }
  // Throws std::bad_optional_access if the plan committed.
  [[nodiscard]] auto error() const -> PlanRefusal { return refusal_.value(); }

private:
  CommitResult result_{};
  std::optional<PlanRefusal> refusal_;
};

struct ReadOptions {
  bool verify_checksums{true};
};

class Snapshot;

// VacuumOptions::retain_after value meaning no restriction (-1).
inline constexpr std::uint64_t kNoRetention =
    std::numeric_limits<std::uint64_t>::max();

struct VacuumOptions {
  double fragmentation_threshold{0.5};
  // Entries above this sequence are kept even when dead, so changes_since
  // from any sequence >= retain_after stays complete. Set by the
  // replication service; kNoRetention (-1), the default, means no
  // restriction.
  std::uint64_t retain_after{kNoRetention};
  // Once this reads true, the call stops at its next check and returns false,
  // with nothing published and its copy removed. Past its last check it runs
  // to the end: that covers the hint write of the compacted file and the
  // commit. Null, the default: never. Must outlive the call.
  const std::atomic<bool>* cancel{nullptr};
  // Optional committed-prefix snapshot: retains every key live at
  // committed_snap (by sequence) and every entry above
  // min(retain_after, committed_snap->sequence()), and records
  // committed_snap->sequence() as the compacted/floor file's vacuum_floor.
  // Must belong to this open DB's history and outlive the call.
  const Snapshot* committed_snap{nullptr};
};

struct Options {
  std::uint64_t max_file_bytes{64ULL * 1024 * 1024};
  unsigned recovery_threads{4};
  bool fail_recovery_on_crc_errors{true};
  Mode initial_mode{Mode::Leader};
  std::uint32_t max_key_bytes{4096};
  std::uint32_t max_value_bytes{4U * 1024 * 1024};
  IoBackend io_backend{IoBackend::Pread};
  BufferPoolOptions buffer_pool{};
  // Most sealed files allowed to wait for their hint file before a rotation
  // waits for the background writer. 0 = unbounded.
  std::uint32_t max_hint_backlog{4};
  // Most bytes a thread's record buffers keep after a call on this DB
  // (default 1 MiB, at least 256 KiB).
  std::size_t thread_scratch_bytes{std::size_t{1} << 20};
  // Most bytes the log of recent deletes holds (default 4 MiB); a del_range
  // is one entry, whatever it covers. A plan read before the oldest delete
  // it still holds is refused as TooOld. 0 keeps none: a plan read before
  // the latest delete is too old.
  std::size_t max_delete_log_bytes{std::size_t{4} << 20};
};

struct SizeLimits {
  std::uint32_t max_key_bytes{4096};
  std::uint32_t max_value_bytes{4U * 1024 * 1024};
};

// A sealed file in a FileManifest, which lists them in log order (a file
// holding no entry first). file_id
// names the file only within its manifest: once nothing holds a file, a later
// one reuses its id. Key anything kept across manifests by data_path.
struct FileInfo {
  std::uint32_t file_id;
  std::filesystem::path data_path;
  std::filesystem::path hint_path;
};

// Non-owning view of a raw committed entry. key/value spans are valid only
// until the iterator advances.
struct DataEntryView {
  std::uint64_t sequence;
  EntryType entry_type;
  std::span<const std::byte> key;
  std::span<const std::byte> value;
};

// Non-owning view of a key/value pair. Spans are valid until the iterator
// that produced them advances.
struct EntryView {
  std::span<const std::byte> key;
  std::span<const std::byte> value;
};

enum class WriteOpKind : std::uint8_t { Put, Del, RangeDel };

// Non-owning view of one write in a WritePlan (Put: key+value; Del: key,
// value empty; RangeDel: key=from, value=to).
// Spans borrow from the WritePlan; valid until it is mutated, moved, or destroyed.
struct WriteOpView {
  WriteOpKind kind;
  BytesView key;
  BytesView value;
};

enum class GuardKind : std::uint8_t { Present, Absent, Unchanged };

// Non-owning view of one point guard in a WritePlan.
// Spans borrow from the WritePlan; valid until it is mutated, moved, or destroyed.
struct GuardView {
  GuardKind kind;
  BytesView key;
};

// Non-owning view of one range guard [from, to) in a WritePlan.
// Spans borrow from the WritePlan; valid until it is mutated, moved, or destroyed.
struct RangeGuardView {
  BytesView from;
  BytesView to;
};

// Thrown by write operations when the engine is degraded. Reads remain
// available. Call DB::resume() for in-process recovery.
//
// The destructor is intentionally inline so the vtable is emitted per TU.
// This avoids a duplicate-symbol link conflict with the module's own vtable.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wweak-vtables"
class DbDegraded : public std::runtime_error {
public:
  explicit DbDegraded(const std::string& reason)
      : std::runtime_error(reason) {}
  DbDegraded(const DbDegraded&) = default;
  DbDegraded& operator=(const DbDegraded&) = default;
  ~DbDegraded() override = default;
};

// Thrown by put/del/apply_batch when the engine is in Follower mode.
class DbFollowerMode : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
  DbFollowerMode(const DbFollowerMode&) = default;
  DbFollowerMode& operator=(const DbFollowerMode&) = default;
  ~DbFollowerMode() override = default;
};

// Thrown by ingest for a slice of a history that is not this node's: the two
// diverged at a promotion. Nothing was written; re-bootstrap from the
// source's manifest.
class DbChangeMarkerMismatch : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
  DbChangeMarkerMismatch(const DbChangeMarkerMismatch&) = default;
  DbChangeMarkerMismatch& operator=(const DbChangeMarkerMismatch&) = default;
  ~DbChangeMarkerMismatch() override = default;
};

// Thrown by every DB operation after DB::close().
class DbClosed : public std::logic_error {
public:
  DbClosed() : std::logic_error("DB is closed") {}
  DbClosed(const DbClosed&) = default;
  DbClosed& operator=(const DbClosed&) = default;
  ~DbClosed() override = default;
};
#pragma clang diagnostic pop

// ---------------------------------------------------------------------------
// PIMPL wrapper classes — forward-declare Impl; method signatures use only
// bytecask::internal:: types (defined above) so mangling is consistent across TUs.
// ---------------------------------------------------------------------------

// Forward declarations (used in return types before full class definitions).
class Snapshot;
class WritePlan;

// ---------------------------------------------------------------------------
// KeyIterator — ascending key walk (reads each key from its record header)
// ---------------------------------------------------------------------------

class KeyIterator {
public:
  struct Impl;

  using iterator_concept = std::input_iterator_tag;
  using value_type       = Bytes;
  using difference_type  = std::ptrdiff_t;

  KeyIterator() noexcept;
  ~KeyIterator();
  KeyIterator(const KeyIterator&) = delete;
  KeyIterator& operator=(const KeyIterator&) = delete;
  KeyIterator(KeyIterator&&) noexcept;
  KeyIterator& operator=(KeyIterator&&) noexcept;

  auto operator*() const -> const Bytes&;
  auto operator++() -> KeyIterator&;
  void operator++(int);
  auto operator==(std::default_sentinel_t) const noexcept -> bool;

private:
  explicit KeyIterator(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
  friend class DB;
  friend class Snapshot;
};

// ---------------------------------------------------------------------------
// EntryIterator — ascending (key, value) walk; values fetched lazily from disk
// ---------------------------------------------------------------------------

class EntryIterator {
public:
  struct Impl;

  using iterator_concept = std::input_iterator_tag;
  using value_type       = EntryView;
  using difference_type  = std::ptrdiff_t;

  EntryIterator() noexcept;
  ~EntryIterator();
  EntryIterator(const EntryIterator&) = delete;
  EntryIterator& operator=(const EntryIterator&) = delete;
  EntryIterator(EntryIterator&&) noexcept;
  EntryIterator& operator=(EntryIterator&&) noexcept;

  auto operator*() const -> const EntryView&;
  auto operator++() -> EntryIterator&;
  void operator++(int);
  auto operator==(std::default_sentinel_t) const noexcept -> bool;

private:
  explicit EntryIterator(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
  friend class DB;
  friend class Snapshot;
};

// ---------------------------------------------------------------------------
// ReverseKeyIterator — descending key walk.
//
// Copyable: required because DB::rkeys_from returns
// subrange<ReverseKeyIterator, ReverseKeyIterator> (sentinel = same type).
// ---------------------------------------------------------------------------

class ReverseKeyIterator {
public:
  struct Impl;

  using iterator_concept = std::input_iterator_tag;
  using value_type       = Bytes;
  using difference_type  = std::ptrdiff_t;

  ReverseKeyIterator() noexcept;
  ~ReverseKeyIterator();
  ReverseKeyIterator(const ReverseKeyIterator& other);
  ReverseKeyIterator& operator=(const ReverseKeyIterator& other);
  ReverseKeyIterator(ReverseKeyIterator&&) noexcept;
  ReverseKeyIterator& operator=(ReverseKeyIterator&&) noexcept;

  auto operator*() const -> const Bytes&;
  auto operator++() -> ReverseKeyIterator&;
  void operator++(int);
  auto operator==(const ReverseKeyIterator&) const noexcept -> bool;
  auto operator==(std::default_sentinel_t) const noexcept -> bool;

private:
  explicit ReverseKeyIterator(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
  friend class DB;
  friend class Snapshot;
};

// ---------------------------------------------------------------------------
// ReverseEntryIterator — descending (key, value) walk.
//
// Move-only; uses default_sentinel_t for end detection.
// ---------------------------------------------------------------------------

class ReverseEntryIterator {
public:
  struct Impl;

  using iterator_concept = std::input_iterator_tag;
  using value_type       = EntryView;
  using difference_type  = std::ptrdiff_t;

  ReverseEntryIterator() noexcept;
  ~ReverseEntryIterator();
  ReverseEntryIterator(const ReverseEntryIterator&) = delete;
  ReverseEntryIterator& operator=(const ReverseEntryIterator&) = delete;
  ReverseEntryIterator(ReverseEntryIterator&&) noexcept;
  ReverseEntryIterator& operator=(ReverseEntryIterator&&) noexcept;

  auto operator*() const -> const EntryView&;
  auto operator++() -> ReverseEntryIterator&;
  void operator++(int);
  auto operator==(std::default_sentinel_t) const noexcept -> bool;

private:
  explicit ReverseEntryIterator(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
  friend class DB;
  friend class Snapshot;
};

// ---------------------------------------------------------------------------
// ChangeIterator — raw committed entries in ascending sequence order.
// Used for replication via DB::changes_since().
// ---------------------------------------------------------------------------

class ChangeIterator {
public:
  struct Impl;

  using iterator_concept = std::input_iterator_tag;
  using value_type       = DataEntryView;
  using difference_type  = std::ptrdiff_t;

  ChangeIterator() noexcept;
  ~ChangeIterator();
  ChangeIterator(const ChangeIterator&) = delete;
  ChangeIterator& operator=(const ChangeIterator&) = delete;
  ChangeIterator(ChangeIterator&&) noexcept;
  ChangeIterator& operator=(ChangeIterator&&) noexcept;

  auto operator*() const -> const DataEntryView&;
  auto operator++() -> ChangeIterator&;
  void operator++(int);
  auto operator==(std::default_sentinel_t) const noexcept -> bool;

private:
  explicit ChangeIterator(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
  friend class DB;
};

// One changes_since result, which is one ingest call: where the slice starts
// and which history it is from, and the entries, read lazily.
struct ChangeBatch {
  ChangeHeader header;
  std::ranges::subrange<ChangeIterator, std::default_sentinel_t> entries;
};

// ---------------------------------------------------------------------------
// Snapshot — frozen, move-only, read-only view of DB state. A moved-from
// snapshot throws std::logic_error from every method but destruction and
// assignment.
// ---------------------------------------------------------------------------

class Snapshot {
public:
  struct Impl;

  // The last write this snapshot sees: all at or below it, none above.
  // A moved-from snapshot throws std::logic_error.
  [[nodiscard]] auto sequence() const -> std::uint64_t;
  // The database's marker at sequence(): with it, the read point of
  // WritePlan(sequence, marker). A moved-from snapshot throws
  // std::logic_error.
  [[nodiscard]] auto marker() const -> ChangeMarker;

  ~Snapshot();
  Snapshot(const Snapshot&) = delete;
  Snapshot& operator=(const Snapshot&) = delete;
  Snapshot(Snapshot&&) noexcept;
  Snapshot& operator=(Snapshot&&) noexcept;

  // A second, independent handle on the same frozen state. It reads what
  // this one reads and outlives it, and the DB, as this one does. Cheap: a
  // reference count. Throws std::bad_alloc only for the handle itself.
  [[nodiscard]] auto clone() const -> Snapshot;

  [[nodiscard]] auto get(const ReadOptions& opts,
                         BytesView key,
                         Bytes& out) const -> bool;
  [[nodiscard]] auto contains_key(const ReadOptions& opts,
                                  BytesView key) const -> bool;

  [[nodiscard]] auto iter_from(const ReadOptions& opts,
                               BytesView from = {}) const
      -> std::ranges::subrange<EntryIterator, std::default_sentinel_t>;
  [[nodiscard]] auto keys_from(const ReadOptions& opts,
                               BytesView from = {}) const
      -> std::ranges::subrange<KeyIterator, std::default_sentinel_t>;
  [[nodiscard]] auto riter_from(const ReadOptions& opts,
                                BytesView from = {}) const
      -> std::ranges::subrange<ReverseEntryIterator, std::default_sentinel_t>;
  [[nodiscard]] auto rkeys_from(const ReadOptions& opts,
                                BytesView from = {}) const
      -> std::ranges::subrange<ReverseKeyIterator, ReverseKeyIterator>;

  // Live keys in [from, to), counted no further than `limit`: returns
  // min(count, limit). At most two record reads, whatever the range holds.
  // Every range [from, to) here must have from < to: from >= to throws
  // std::invalid_argument.
  [[nodiscard]] auto count_keys(BytesView from, BytesView to,
                                std::size_t limit) const -> std::size_t;

private:
  explicit Snapshot(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
  friend class DB;
  friend class WritePlan;
};

// ---------------------------------------------------------------------------
// FileManifest — sealed file inventory returned by DB::create_manifest().
// ---------------------------------------------------------------------------

struct FileManifest {
  Snapshot snap;
  std::vector<FileInfo> files;
  std::uint64_t through_sequence{0};
};

// ---------------------------------------------------------------------------
// WritePlan — conditional write + guard vocabulary for DB::apply_batch(). A
// moved-from plan, such as one passed to apply_batch, throws
// std::logic_error from every method but read_sequence() and read_marker()
// (nullopt), destruction and assignment, and so does apply_batch given one.
// ---------------------------------------------------------------------------

class WritePlan {
public:
  struct Impl;

  WritePlan();
  explicit WritePlan(SizeLimits limits);
  // A plan checked against a read point: Snapshot::sequence() and
  // Snapshot::marker() of the snapshot its reads came from. Plain data: no
  // snapshot is held, so it can be built away from the reads, in another
  // process. One read on another history (before a crash, across a
  // failover) is refused as TooOld.
  WritePlan(std::uint64_t read_sequence, ChangeMarker marker,
            SizeLimits limits = {});
  // A plan checked against snap itself, which it holds until apply_batch
  // returns. A key absent in snap and absent now is unchanged, even if
  // written and deleted again between; never refused as TooOld for the
  // delete log's horizon, though a snapshot from another history or past
  // the latest sequence is refused as TooOld. A moved-from snap throws
  // std::invalid_argument.
  explicit WritePlan(Snapshot snap);
  ~WritePlan();
  WritePlan(const WritePlan&) = delete;
  WritePlan& operator=(const WritePlan&) = delete;
  WritePlan(WritePlan&&) noexcept;
  WritePlan& operator=(WritePlan&&) noexcept;

  void put(BytesView key, BytesView value);
  void del(BytesView key);
  void del_range(BytesView from, BytesView to);  // from >= to throws

  void ensure_present(BytesView key);
  void ensure_absent(BytesView key);
  // Require a snapshot or a read sequence; throw std::logic_error without one.
  void ensure_unchanged(BytesView key);
  void ensure_range_unchanged(BytesView from, BytesView to);  // from >= to throws

  [[nodiscard]] auto read_sequence() const noexcept
      -> std::optional<std::uint64_t>;
  [[nodiscard]] auto read_marker() const noexcept
      -> std::optional<ChangeMarker>;
  [[nodiscard]] auto empty() const -> bool;
  // Spans borrow from the WritePlan; valid until it is mutated, moved, or destroyed.
  [[nodiscard]] auto writes() const -> std::vector<WriteOpView>;
  // Spans borrow from the WritePlan; valid until it is mutated, moved, or destroyed.
  [[nodiscard]] auto guards() const -> std::vector<GuardView>;
  // Spans borrow from the WritePlan; valid until it is mutated, moved, or destroyed.
  [[nodiscard]] auto range_guards() const -> std::vector<RangeGuardView>;

private:
  std::unique_ptr<Impl> impl_;
  friend class DB;
};

// ---------------------------------------------------------------------------
// DB — SWMR key-value store. Non-copyable and non-moveable.
// ---------------------------------------------------------------------------

class DB {
public:
  struct Impl;

  [[nodiscard]] static auto open(std::filesystem::path dir,
                                 Options opts = {}) -> DB;

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;
  DB(DB&&) = delete;
  DB& operator=(DB&&) = delete;
  // Calls close() if it was not called, and swallows its errors.
  ~DB();

  // Makes every write durable, writes the hint files and releases the
  // directory lock. Returns only if every acknowledged write is durable;
  // throws std::system_error or DbDegraded otherwise. The DB is closed
  // either way; afterwards operations throw DbClosed. Idempotent.
  void close();

  [[nodiscard]] auto get(const ReadOptions& opts,
                         BytesView key,
                         Bytes& out) const -> bool;
  auto put(const WriteOptions& opts,
           BytesView key, BytesView value) -> CommitResult;
  [[nodiscard]] auto del(const WriteOptions& opts,
                        BytesView key) -> std::optional<CommitResult>;
  // Throws std::invalid_argument, before anything is written, if from >= to.
  auto del_range(const WriteOptions& opts,
                BytesView from, BytesView to) -> CommitResult;
  [[nodiscard]] auto contains_key(const ReadOptions& opts,
                                  BytesView key) const -> bool;

  [[nodiscard]] auto mode() const noexcept -> Mode;
  void set_mode(Mode mode);

  [[nodiscard]] auto is_degraded() const noexcept -> bool;
  [[nodiscard]] auto degraded_reason() const -> std::string;
  void resume();

  [[nodiscard]] auto snapshot() const -> Snapshot;
  // A refused plan (PlanRefusal) is returned, not thrown; nothing is written.
  [[nodiscard]] auto apply_batch(WriteOptions opts, WritePlan plan)
      -> ApplyResult;

  [[nodiscard]] auto iter_from(const ReadOptions& opts,
                               BytesView from = {}) const
      -> std::ranges::subrange<EntryIterator, std::default_sentinel_t>;
  [[nodiscard]] auto keys_from(const ReadOptions& opts,
                               BytesView from = {}) const
      -> std::ranges::subrange<KeyIterator, std::default_sentinel_t>;
  [[nodiscard]] auto riter_from(const ReadOptions& opts,
                                BytesView from = {}) const
      -> std::ranges::subrange<ReverseEntryIterator, std::default_sentinel_t>;
  [[nodiscard]] auto rkeys_from(const ReadOptions& opts,
                                BytesView from = {}) const
      -> std::ranges::subrange<ReverseKeyIterator, ReverseKeyIterator>;

  [[nodiscard]] auto vacuum(VacuumOptions opts = {}) -> bool;

  // Highest sequence up to which vacuum has made drop decisions on this
  // database. Monotonic; DB::truncate_after refuses any sequence below it.
  // Throws DbClosed after close().
  [[nodiscard]] auto vacuum_floor() const -> std::uint64_t;

  // Offline log rewind: truncates a closed database at dir back to sequence
  // (verifying marker_at(sequence) == marker). Throws std::system_error if
  // dir is missing or open. Returns false without mutating the log if
  // sequence < vacuum_floor, sequence > durable_sequence, marker disagrees,
  // or sequence falls strictly inside an atomic batch.
  [[nodiscard]] static auto truncate_after(
      const std::filesystem::path& dir, std::uint64_t sequence,
      ChangeMarker marker) -> bool;

  [[nodiscard]] auto durable_sequence(
      std::uint64_t min_sequence = 0,
      std::chrono::milliseconds timeout = std::chrono::milliseconds{0}) const
      -> std::uint64_t;

  [[nodiscard]] auto create_manifest() -> FileManifest;

  // One slice of this node's history for ingest: the whole units above
  // from_sequence that were durable at snap, cut after the unit that passes
  // max_bytes, with a header naming the marker at from_sequence.
  [[nodiscard]] auto changes_since(const Snapshot& snap,
                                   std::uint64_t from_sequence,
                                   std::size_t max_bytes = kUnlimitedBytes)
      const -> ChangeBatch;

  // Returns all change markers in this database's history, sorted ascending by
  // since_sequence. Lock-free; works in both modes and when degraded. Throws
  // DbClosed after close().
  [[nodiscard]] auto markers() const -> std::vector<ChangeMarker>;

  // Strictly read-only inspection of a closed database directory: returns all
  // change markers sorted ascending by since_sequence without creating,
  // modifying, truncating, or deleting any file. Throws std::system_error
  // (EWOULDBLOCK) if a live DB holds the directory lock (not enforced on
  // WASM/Emscripten, where flock is a no-op), and std::runtime_error on data
  // corruption or conflicting/unrelated duplicate markers.
  [[nodiscard]] static auto markers(const std::filesystem::path& dir)
      -> std::vector<ChangeMarker>;

  // Applies one slice, as changes_since produced it. Before anything is
  // written: a slice starting past durable_sequence() is a gap
  // (std::invalid_argument); one from a history that diverged at a
  // promotion is a fork (DbChangeMarkerMismatch).
  // When boundary_snaps is non-null, captures durable post-sync Snapshots at
  // every commit-unit boundary u_seq >= min_snapshot_seq plus the end-of-slice
  // boundary (with no duplicates). On an empty or all-duplicate slice, clears
  // *boundary_snaps; on any throw, leaves *boundary_snaps untouched. If
  // wrapping the returned Snapshot handles throws std::bad_alloc after ingest
  // synced and published, *boundary_snaps stays untouched while the ingest
  // itself is durable (durable_sequence()).
  void ingest(const ChangeHeader& header,
              std::span<const DataEntryView> entries,
              std::uint64_t min_snapshot_seq = 0,
              std::vector<Snapshot>* boundary_snaps = nullptr);

  [[nodiscard]] auto stats() const -> std::map<std::string, std::int64_t>;

private:
  explicit DB(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

} // namespace bytecask::internal

// ---------------------------------------------------------------------------
// bytecask namespace aliases — bring all bytecask::internal types into bytecask.
//
// This allows callers to write bytecask::DB, bytecask::WriteOptions, etc.
// Guarded so the impl file (which imports the module) does not see these
// aliases, which would conflict with the module-exported types.
// ---------------------------------------------------------------------------

#ifndef BYTECASK_HPP_IMPL_MODE
namespace bytecask {

using Bytes                = internal::Bytes;
using BytesView            = internal::BytesView;
using Mode                 = internal::Mode;
using IoBackend            = internal::IoBackend;
using BufferPoolOptions    = internal::BufferPoolOptions;
using EntryType            = internal::EntryType;
using WriteOptions         = internal::WriteOptions;
using CommitResult         = internal::CommitResult;
using PlanRefusal          = internal::PlanRefusal;
using ApplyResult          = internal::ApplyResult;
using ReadOptions          = internal::ReadOptions;
using VacuumOptions        = internal::VacuumOptions;
using internal::kNoRetention;
using Options              = internal::Options;
using SizeLimits           = internal::SizeLimits;
using FileInfo             = internal::FileInfo;
using DataEntryView        = internal::DataEntryView;
using EntryView            = internal::EntryView;
using WriteOpKind          = internal::WriteOpKind;
using WriteOpView          = internal::WriteOpView;
using GuardKind            = internal::GuardKind;
using GuardView            = internal::GuardView;
using RangeGuardView       = internal::RangeGuardView;
using ChangeMarker         = internal::ChangeMarker;
using internal::kOriginMarker;
using ChangeHeader         = internal::ChangeHeader;
using ChangeBatch          = internal::ChangeBatch;
using internal::kUnlimitedBytes;
using DbDegraded           = internal::DbDegraded;
using DbFollowerMode       = internal::DbFollowerMode;
using DbChangeMarkerMismatch = internal::DbChangeMarkerMismatch;
using DbClosed             = internal::DbClosed;
using DB                   = internal::DB;
using Snapshot             = internal::Snapshot;
using WritePlan            = internal::WritePlan;
using FileManifest         = internal::FileManifest;
using KeyIterator          = internal::KeyIterator;
using EntryIterator             = internal::EntryIterator;
using ReverseKeyIterator        = internal::ReverseKeyIterator;
using ReverseEntryIterator      = internal::ReverseEntryIterator;
using ChangeIterator            = internal::ChangeIterator;

} // namespace bytecask
#endif // BYTECASK_HPP_IMPL_MODE

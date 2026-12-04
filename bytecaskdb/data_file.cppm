// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — append-only data file writes and random-access reads

module;
#include <array>
#include <atomic>
#include <cassert>
#ifdef BYTECASK_TESTING
#include "fault_injector.h"
#endif
#include <cerrno>
#include <concepts>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdio.h>
#include <string>
#include <string_view>
#include <sys/uio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <algorithm>
#include <vector>
#include <ranges>

// macOS does not provide fdatasync; use F_FULLFSYNC which actually flushes
// to physical storage (fdatasync on macOS is a no-op shim).
#ifdef __APPLE__
static inline int portable_fdatasync(int fd) { return fcntl(fd, F_FULLFSYNC); }
#else
static inline int portable_fdatasync(int fd) { return fdatasync(fd); }
#endif

export module bytecask.data_file;

export import bytecask.file_id;

import bytecask.util;
import bytecask.buffer_pool;
import bytecask.data_entry;
import bytecask.types;

namespace bytecask {

// Byte offset into a data file, as returned by append() and consumed by read().
export using Offset = std::uint64_t;

// Offsets reach pread and pwrite as off_t. A 32-bit off_t would make every
// narrow<off_t> refuse an offset from 2 GiB up.
static_assert(sizeof(off_t) == 8, "data files need a 64-bit off_t");

// Reached only when an exclusive create loses to an existing file, which means
// the caller handed back a name the database already used. Opening it for write
// would silently adopt the sealed file's length and append past its end; those
// entries are then invisible to recovery, because hint generation skips any
// file whose hint already exists. Aborts rather than throws — see panic().
[[noreturn]] inline void panic_on_reused_path(
    const std::filesystem::path &path) {
  panic(std::format(
      "data file '{}' already exists. A new writable data file must never "
      "reuse a name; appending to an already-sealed file loses every appended "
      "entry at recovery.",
      path.string()));
}

// ---------------------------------------------------------------------------
// DataFile — abstract base for all data file implementations.
//
// Provides the read interface that the engine uses polymorphically.
// The file registry stores shared_ptr<DataFile>; readers call read_value()
// and sweeps call read_raw() without knowing or caring whether the file is
// writable or read-only mmap-backed.
export class DataFile {
public:
  virtual ~DataFile();
  DataFile(const DataFile &) = delete;
  DataFile &operator=(const DataFile &) = delete;

  // Copies the bytes at offset into dst, stopping at size(), and returns how
  // many it copied. The read behind DataFileIterator, which sweeps a whole
  // file in large chunks: it never reads through or admits into the buffer
  // pool, so a vacuum or hint pass does not flush the working set (buffer
  // pool design §7).
  [[nodiscard]] virtual auto read_raw(Offset offset,
                                      std::span<std::byte> dst) const
      -> std::size_t = 0;

  virtual void read_value(Offset offset, std::uint16_t key_size,
                          std::uint32_t value_size, bool verify,
                          std::vector<std::byte> &io_buf,
                          std::vector<std::byte> &out) const = 0;

  [[nodiscard]] virtual auto size() const noexcept -> Offset = 0;

  // The record at offset, its key and value sizes taken from its own header:
  // one frame lookup and no copy on a pool-backed file, the mapping on an
  // mmap one, and on a pread one a single speculative read that a record
  // longer than it guessed completes with one more. value_size_hint sizes
  // that guess — the value size the caller expects, or 0 when it does not
  // know one. CRC-checked when verify. Spans point into the frame the lease
  // pins, the mapping, or io_buf, and are valid until the next call with the
  // same io_buf and lease. Each back-end implements it by name rather than
  // through a base default, so the copying ones cost one virtual call, not
  // two.
  [[nodiscard]] virtual auto lend_record(Offset offset,
                                         std::uint32_t value_size_hint,
                                         bool verify,
                                         std::vector<std::byte> &io_buf,
                                         FrameLease &lease) const
      -> DataEntryView = 0;

  [[nodiscard]] auto path() const -> const std::filesystem::path & {
    return path_;
  }

  // The id the engine registered this file under, held for as long as this
  // object lives (bytecask.file_id). Null for a file the engine has not
  // registered: vacuum's staging copy, or one a test opens.
  [[nodiscard]] auto id_lease() const noexcept
      -> const std::shared_ptr<const FileId> & {
    return id_;
  }
  // The engine id and the process-unique serial. Throw for an unregistered
  // file.
  [[nodiscard]] auto id() const -> std::uint32_t {
    return checked_id(id_, "DataFile").id();
  }
  [[nodiscard]] auto serial() const -> std::uint64_t {
    return checked_id(id_, "DataFile").serial();
  }
  // Set once, by the factories below, before the file is shared.
  void adopt_id(std::shared_ptr<const FileId> id) {
    if (id_) throw std::logic_error{"DataFile: engine id already set"};
    id_ = std::move(id);
  }

protected:
  explicit DataFile(std::filesystem::path path) : path_{std::move(path)} {}
  DataFile(DataFile &&) noexcept = default;
  DataFile &operator=(DataFile &&) noexcept = default;
  std::filesystem::path path_;

private:
  std::shared_ptr<const FileId> id_;
};

DataFile::~DataFile() = default;

// Writable data files are zero-filled this far ahead of the write cursor,
// never past their capacity. See WritableFileOps::ensure_zeroed.
export inline constexpr std::size_t kZeroFillChunkBytes = 4 * 1024 * 1024;

// append_entries splits a write into pwritev calls of at most this many
// entries (at most three iovecs each) and this many bytes. Linux transfers at most
// 0x7ffff000 bytes per call and returns short above it, which append_entries
// would report as a failed write; 1 GiB keeps every call under that, and
// under INT_MAX where the platform limit is that.
export inline constexpr std::size_t kMaxEntriesPerWritev = IOV_MAX / 4;
export inline constexpr std::size_t kMaxBytesPerWritev = std::size_t{1} << 30;

#ifdef BYTECASK_TESTING
// The limits append_entries uses in test builds. Entries default to 2, so
// ordinary tests cross chunk boundaries; a test sets the production values,
// or a byte limit small enough to split a batch, and restores them. Not
// synchronised: set it while no write is running.
export struct WritevLimits {
  std::size_t entries;
  std::size_t bytes;
};
export inline WritevLimits test_writev_limits{2, kMaxBytesPerWritev};
#endif

// Scratch append_entries serializes a chunk's entries into, back to back.
inline auto append_scratch() -> std::vector<std::byte> & {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
  // TLS: scratch — one chunk's entries. Reused by the one thread that
  // appends, so the commit path allocates only while it grows; a chunk is
  // cut at the DB's thread_scratch_bytes (#384).
  thread_local std::vector<std::byte> buf;
#pragma clang diagnostic pop
  return buf;
}

#ifdef BYTECASK_TESTING
// Bytes the calling thread's append scratch holds between writes.
export [[nodiscard]] inline auto append_scratch_bytes() noexcept
    -> std::size_t {
  return append_scratch().capacity();
}
#endif

// ---------------------------------------------------------------------------
// WritableDataFile — pure interface for the write API.
//
// The engine's write path (execute_slots, ingest, vacuum, resume) calls
// append_entry / append_entries / sync / truncate on the active file.
// This interface makes the concrete writable implementation swappable.
export class WritableDataFile : public DataFile {
public:
  ~WritableDataFile() override;

  [[nodiscard]] virtual auto append_entry(
      std::uint64_t sequence, EntryType entry_type,
      std::span<const std::byte> key,
      std::span<const std::byte> value) -> Offset = 0;

  // scratch_bytes is the DB's Options::thread_scratch_bytes: a chunk is
  // cut before the bytes it copies pass it.
  virtual void append_entries(std::span<const DataEntryView> entries,
                              std::span<Offset> offsets_out,
                              std::size_t scratch_bytes) = 0;

  virtual void sync() = 0;

  virtual void truncate(Offset new_size) = 0;

  // Releases the zero-filled tail: truncates the file to size() and syncs
  // the new length. Called once, when the file is sealed, so that a sealed
  // file's physical size is its logical size. Unlike truncate() this never
  // touches a mapping, so it is safe while readers hold snapshots of this
  // file: every published offset lies below size().
  virtual void shrink_to_fit() = 0;

protected:
  explicit WritableDataFile(std::filesystem::path path)
      : DataFile{std::move(path)} {}
};

WritableDataFile::~WritableDataFile() = default;

// ---------------------------------------------------------------------------
// Write-path I/O policies.
//
// One per writable back-end. A policy owns whatever state that back-end needs
// beyond the file descriptor, answers point reads of the active file, and is
// told about bytes as they are appended. Back-ends select one at compile time
// — WritableFileOps and WritablePosixFile are templates on it — so a back-end
// neither pays for nor can reach another back-end's state.
//
// The two roles are used by different holders: WritableFileOps calls publish()
// from the append path, WritablePosixFile calls fetch_upto() and reads kResident
// from the read path. WritableMmapDataFile serves its own reads from the
// mapping and uses only the append half.
// ---------------------------------------------------------------------------

// Bytes of the whole record a header describes: header, key, value, CRC.
constexpr auto record_bytes(const EntryHeader &hdr) noexcept -> std::size_t {
  return kHeaderSize + hdr.key_size + hdr.value_size + kCrcSize;
}

// The record in `raw`, which holds exactly its bytes, header through CRC;
// `hdr` is its header, already parsed. Throws std::runtime_error on a CRC
// mismatch when verify.
auto record_view(std::span<const std::byte> raw, const EntryHeader &hdr,
                 bool verify) -> DataEntryView {
  if (verify)
    (void)parse_header_and_verify(raw);
  const auto body = raw.subspan(kHeaderSize);
  return DataEntryView{
      .sequence = hdr.sequence,
      .entry_type = hdr.entry_type,
      .key = body.subspan(0, hdr.key_size),
      .value = body.subspan(hdr.key_size, hdr.value_size),
  };
}

// How much to read first for the record at offset: the header, a key budget
// and the hinted value, or, with no hint, the rest of the page — a record's
// header, key and a short value usually share it. Bounded by end.
constexpr auto first_read_length(Offset offset, std::uint32_t value_size_hint,
                                 Offset end) noexcept -> std::size_t {
  constexpr std::size_t kKeyBudget = 256;
  constexpr std::size_t kPage = 4096;
  const auto len =
      value_size_hint != 0
          ? kHeaderSize + kKeyBudget + value_size_hint + kCrcSize
          : std::max(kHeaderSize + kKeyBudget + kCrcSize,
                     kPage - static_cast<std::size_t>(offset % kPage));
  return static_cast<std::size_t>(
      std::min<std::uint64_t>(len, end > offset ? end - offset : 0));
}

// The errors for a record that does not fit below end. They carry the file,
// the offset and what the header claims: a plausible sequence and sizes say
// the end moved under the reader, garbage says the offset does not start a
// record.
[[noreturn]] void throw_header_past_end(const std::filesystem::path &path,
                                        Offset offset, Offset end) {
  throw std::runtime_error{std::format(
      "bytecask: record header past the end of file: '{}' offset {} end {}",
      path.string(), offset, end)};
}
[[noreturn]] void throw_record_past_end(const std::filesystem::path &path,
                                        Offset offset, const EntryHeader &hdr,
                                        Offset end) {
  throw std::runtime_error{std::format(
      "bytecask: corrupt data file — record extends past the end: '{}' "
      "offset {} end {}, header sequence {} key_size {} value_size {} ({} "
      "bytes)",
      path.string(), offset, end, hdr.sequence, hdr.key_size, hdr.value_size,
      record_bytes(hdr))};
}

// A record read through fetch(offset, len, dst), which reads up to len
// bytes and returns how many, short only where the file ends: one fetch of
// first_read_length(), then, only when the record is longer than that, one
// for the rest. The first fetch over-reads past the record up to end, and
// may meet the end of the file below it — resume() cuts the active file
// under readers that loaded its end before the cut (#246) — so only the
// record's own bytes have to be there. The spans point into io_buf.
template <typename Fetch>
auto fetch_record(const std::filesystem::path &path, Offset offset,
                  std::uint32_t value_size_hint, Offset end, bool verify,
                  std::vector<std::byte> &io_buf, Fetch &&fetch)
    -> DataEntryView {
  const auto first = first_read_length(offset, value_size_hint, end);
  if (first < kHeaderSize) throw_header_past_end(path, offset, end);
  io_buf.resize(first);
  const std::size_t got = fetch(offset, first, io_buf.data());
  if (got < kHeaderSize) throw_short_read(offset, kHeaderSize, got);
  const auto hdr = bytecask::read_header(
      std::span<const std::byte>{io_buf.data(), kHeaderSize});
  const auto total = record_bytes(hdr);
  if (offset + total > end) throw_record_past_end(path, offset, hdr, end);
  if (total > got) {
    if (got < first) throw_short_read(offset, total, got);
    io_buf.resize(total);
    const std::size_t rest =
        fetch(offset + first, total - first, io_buf.data() + first);
    if (rest < total - first) throw_short_read(offset, total, first + rest);
  }
  return record_view(std::span<const std::byte>{io_buf.data(), total}, hdr,
                     verify);
}

#ifdef BYTECASK_TESTING
// Testing builds only: a record read through fd that fails says where fd
// really points and what the same bytes read now, so a soak failure can
// tell a reused descriptor from bytes that changed under the reader.
template <typename Read>
auto diagnose_fd_read(int fd, const std::filesystem::path &path, Offset offset,
                      const char *kind, Read &&read) -> DataEntryView {
  try {
    return read();
  } catch (const std::runtime_error &e) {
    std::string target(512, '\0');
    const auto proc = std::format("/proc/self/fd/{}", fd);
    const auto n = ::readlink(proc.c_str(), target.data(), target.size());
    target.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
    struct stat by_fd {};
    struct stat by_path {};
    const auto fd_ok = ::fstat(fd, &by_fd) == 0;
    const auto path_ok = ::stat(path.c_str(), &by_path) == 0;
    std::array<std::byte, kHeaderSize> hdr{};
    const auto got = ::pread(fd, hdr.data(), hdr.size(), narrow<off_t>(offset));
    std::string reread = "short";
    if (got == std::ssize(hdr)) {
      const auto h = bytecask::read_header(std::span<const std::byte>{hdr});
      reread = std::format("sequence {} key_size {} value_size {}", h.sequence,
                           h.key_size, h.value_size);
    }
    auto what = std::format(
        "{} [{} fd {} -> '{}', fd inode {} size {}, path inode {} size {}; "
        "reread now: {}]",
        e.what(), kind, fd, target, fd_ok ? by_fd.st_ino : 0,
        fd_ok ? by_fd.st_size : -1, path_ok ? by_path.st_ino : 0,
        path_ok ? by_path.st_size : -1, reread);
    // Keep the type: callers tell an I/O error from corruption by it, as
    // they would in a build without this diagnostic.
    if (const auto *se = dynamic_cast<const std::system_error *>(&e))
      throw std::system_error{se->code(), what};
    throw std::runtime_error{what};
  }
}
#endif

// The zero-copy read behind lend_record for the two pool-backed files: the
// record's spans point into the frame the lease pins when the whole record —
// header through CRC — lies inside one resident frame below file_size.
// nullopt otherwise, with nothing pinned; the caller copies instead. That
// covers a straddling record, a non-resident frame and a lost race alike.
auto lend_from_pool(BufferPool &pool, std::uint64_t file_key,
                    Offset file_size, Offset offset, bool verify,
                    FrameLease &lease) -> std::optional<DataEntryView> {
  const auto bytes = pool.view(file_key, offset, file_size, lease);
  if (bytes.size() < kHeaderSize) {
    lease.reset();
    return std::nullopt;
  }
  const auto hdr = bytecask::read_header(bytes);
  const auto total = record_bytes(hdr);
  if (total > bytes.size()) {
    lease.reset();
    return std::nullopt;
  }
  auto view = record_view(bytes.first(total), hdr, verify);
  pool.note_hit();
  return view;
}

// The point read behind read_value for the two pool-backed files: assigns
// the value into out straight from the frame — the same one allocation and
// copy the mmap path does, with no zero-fill of out and no run bookkeeping —
// when the bytes it needs lie in one resident frame. With verify, that is
// the whole entry, checked in place. Returns false, with nothing pinned,
// when they do not; the caller then reads through the pool the long way.
auto read_value_from_pool(BufferPool &pool, std::uint64_t file_key,
                          Offset file_size, Offset offset,
                          std::uint16_t key_size, std::uint32_t value_size,
                          bool verify, std::vector<std::byte> &out) -> bool {
  FrameLease lease;
  if (verify) {
    const auto total = kHeaderSize + key_size + value_size + kCrcSize;
    const auto bytes = pool.view(file_key, offset, file_size, lease);
    if (bytes.size() < total) return false;
    const auto entry = bytes.first(total);
    (void)parse_header_and_verify(entry);
    const auto value = entry.subspan(kHeaderSize + key_size, value_size);
    out.assign(value.begin(), value.end());
  } else {
    const auto val_offset = offset + kHeaderSize + key_size;
    const auto bytes = pool.view(file_key, val_offset, file_size, lease);
    if (bytes.size() < value_size) return false;
    out.assign(bytes.begin(), bytes.begin() + value_size);
  }
  pool.note_hit();
  return true;
}

// How many of the len bytes wanted at offset lie below end.
constexpr auto bytes_below(Offset offset, std::size_t len, Offset end) noexcept
    -> std::size_t {
  return offset >= end
             ? 0
             : static_cast<std::size_t>(std::min<Offset>(len, end - offset));
}

// pread(2) back-end. Stateless: every publish() call compiles away.
export struct PreadIo {
  // Nothing is held in memory: the file's read methods pread it.
  static constexpr bool kResident = false;

  void publish(Offset, std::span<const ::iovec>) const noexcept {}

  [[nodiscard]] auto fetch_upto(int fd, Offset offset, std::size_t len,
                                Offset /*logical_end*/, std::byte *dst) const
      -> std::size_t {
    return pread_upto(fd, offset, {dst, len});
  }
};

// Buffer pool back-end: appended bytes go into the pool as they are written,
// so the active file stays resident and read-your-own-writes never touches
// disk (design §5). A frame the writer could not claim falls through to pread
// inside read_at, which is coherent because the active file is never opened
// O_DIRECT.
export class PoolIo {
public:
  PoolIo(std::shared_ptr<BufferPool> pool, std::uint64_t file_key) noexcept
      : pool_{std::move(pool)}, file_key_{file_key} {}

  // The bytes are in memory: reads try lend() and read_value() first.
  static constexpr bool kResident = true;

  // One append_resident per iovec, so nothing is re-read or re-gathered.
  void publish(Offset start, std::span<const ::iovec> iov) const {
    auto at = static_cast<std::uint64_t>(start);
    for (const auto &v : iov) {
      pool_->append_resident(
          file_key_, at,
          std::span{static_cast<const std::byte *>(v.iov_base), v.iov_len});
      at += v.iov_len;
    }
  }

  // logical_end is the file size the pool bounds admission by; unlike a sealed
  // file's, it moves with every append.
  [[nodiscard]] auto fetch_upto(int fd, Offset offset, std::size_t len,
                                Offset logical_end, std::byte *dst) const
      -> std::size_t {
    return pool_->read_upto(file_key_, PoolFile{.buffered = fd, .direct = -1, .sealed = false},
                            offset, len, logical_end, dst);
  }

  // Zero-copy entry and point read out of the frames the writer filled,
  // bounded by the active file's logical end. See lend_from_pool and
  // read_value_from_pool.
  [[nodiscard]] auto lend(Offset offset, bool verify, Offset logical_end,
                          FrameLease &lease) const
      -> std::optional<DataEntryView> {
    return lend_from_pool(*pool_, file_key_, logical_end, offset, verify,
                          lease);
  }
  [[nodiscard]] auto read_value(Offset offset, std::uint16_t key_size,
                                std::uint32_t value_size, bool verify,
                                Offset logical_end,
                                std::vector<std::byte> &out) const -> bool {
    return read_value_from_pool(*pool_, file_key_, logical_end, offset,
                                key_size, value_size, verify, out);
  }

private:
  // Shared, not borrowed: the file lends spans into the pool's frames and
  // can outlive the DB in an iterator's hands, so the pool outlives the file.
  std::shared_ptr<BufferPool> pool_;  // never null
  std::uint64_t file_key_;  // the file's serial
};

// ---------------------------------------------------------------------------
// WritableFileOps — shared write-path state and logic.
//
// Module-internal composition helper. WritableMmapDataFile and every
// WritablePosixFile instantiation hold one and delegate write/scan operations
// to it. Read methods remain class-specific.
// ---------------------------------------------------------------------------

template <typename Io>
struct WritableFileOps {
  WritableFileOps() = default;
  explicit WritableFileOps(Io io) : io_{std::move(io)} {}

  int fd_{-1};
  // Logical end: the next append lands here. Written only under write_mu_,
  // but every point read of the active file loads it (the pool bounds
  // admission by it, and fetch passes it to every back-end alike), so it is
  // atomic. Release/acquire, not relaxed: fetch_record reads past the record
  // it was asked for — a first read sized by a key budget or to the page
  // end, bounded only by this — so a reader touches bytes no published state
  // names, and under the buffer pool those bytes are frame memory an append
  // wrote. The release in advance() orders that append's frame copy before
  // any reader that sees the new end (found by the chaos soak, #92). Both
  // are plain moves on x86.
  std::atomic<Offset> offset_{0};
  [[nodiscard]] auto logical_end() const noexcept -> Offset {
    return offset_.load(std::memory_order_acquire);
  }
  void advance(Offset bytes) noexcept {
    offset_.store(offset_.load(std::memory_order_relaxed) + bytes,
                  std::memory_order_release);
  }
  void set_logical_end(Offset end) noexcept {
    offset_.store(end, std::memory_order_release);
  }
  Offset zeroed_end_{0};   // physical end: zeros written through here
  std::size_t capacity_{0};  // zero-fill never extends past this (0 = off)
  std::array<std::byte, kHeaderSize + kCrcSize> hdr_crc_buf_{};
  Io io_{};

  [[nodiscard]] auto append_entry(std::uint64_t sequence, EntryType entry_type,
                                  std::span<const std::byte> key,
                                  std::span<const std::byte> value) -> Offset {
#ifdef BYTECASK_TESTING
    FAULT_INJECTION(io_data_file_append);
#endif
    const auto entry_offset = logical_end();

    write_header_and_crc(hdr_crc_buf_, sequence, entry_type, key, value);

    const std::array<::iovec, 4> iov{{
        {hdr_crc_buf_.data(), kHeaderSize},
        {const_cast<std::byte *>(key.data()), key.size()},
        {const_cast<std::byte *>(value.data()), value.size()},
        {hdr_crc_buf_.data() + kHeaderSize, kCrcSize},
    }};
    const auto total = kHeaderSize + key.size() + value.size() + kCrcSize;
    ensure_zeroed(entry_offset + static_cast<Offset>(total));

#ifdef BYTECASK_TESTING
    FAULT_CACHE_WRITE(fd_, entry_offset, total);
#endif
    const auto written = ::pwritev(fd_, iov.data(), std::ssize(iov),
                                   narrow<off_t>(entry_offset));
#ifdef BYTECASK_TESTING
    FAULT_INJECTION_POST_WRITE(io_data_file_append_partial,
                               fd_, entry_offset, total);
#endif
    check_write(written, total, "WritableFileOps::append_entry");

    io_.publish(entry_offset, iov);
    advance(static_cast<Offset>(total));
    return entry_offset;
  }

  // Serializes each chunk of entries into one buffer — header, key, value
  // and CRC back to back — and writes it with one iovec, not four per entry:
  // the kernel faults in and walks every iovec it is handed, which on the
  // commit path was ~10% of the serial section (a TPROC-C batch is a few
  // hundred small entries), and the pool is published a frame at a time
  // rather than once per piece. A value above kInlineValueBytes is not
  // copied: it gets an iovec of its own, pointing at the caller's bytes.
  void append_entries(std::span<const DataEntryView> entries,
                      std::span<Offset> offsets_out, std::size_t scratch_bytes) {
    assert(entries.size() == offsets_out.size());
    if (entries.empty()) return;

#ifdef BYTECASK_TESTING
    const auto max_entries = test_writev_limits.entries;
    const auto max_bytes = test_writev_limits.bytes;
#else
    constexpr auto max_entries = kMaxEntriesPerWritev;
    constexpr auto max_bytes = kMaxBytesPerWritev;
#endif

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
    struct Piece {
      const std::byte *ext;  // out-of-line value, or nullptr: buf[at, at+len)
      std::size_t at;
      std::size_t len;
    };
    // TLS: scratch — the chunk's pieces in order: a range of buf, or an
    // out-of-line value. Kept as offsets while buf may still grow; iovecs are
    // made once it is done.
    thread_local std::vector<Piece> pieces;
    // TLS: scratch — the pieces as iovecs, rebuilt per chunk.
    thread_local std::vector<::iovec> iov;
#pragma clang diagnostic pop
    ScratchUse buf_use{append_scratch(), scratch_bytes};
    auto &buf = buf_use.buf();

    const auto to_iovecs = [&] {
      iov.clear();
      for (const auto &p : pieces) {
        auto *at = p.ext ? const_cast<std::byte *>(p.ext) : buf.data() + p.at;
        iov.push_back({at, p.len});
      }
    };
    // Appends buf[from, buf.size()) to the pieces. A run is never empty: it
    // holds at least a CRC. The pieces cover buf in order, so a buffer run
    // before this one ends at `from`, and is extended rather than split.
    const auto run_to_end = [&](std::size_t from) {
      assert(buf.size() > from);
      if (!pieces.empty() && pieces.back().ext == nullptr) {
        assert(pieces.back().at + pieces.back().len == from);
        pieces.back().len += buf.size() - from;
      } else {
        pieces.push_back({nullptr, from, buf.size() - from});
      }
    };
    const auto put = [&](const std::byte *p, std::size_t n) {
      buf.insert(buf.end(), p, p + n);
    };

    // One entry always fits within the lowest limit a DB can set, so a chunk
    // cut at the limit never holds a lone entry over it.
    static_assert(kHeaderSize + std::numeric_limits<std::uint16_t>::max() +
                      kInlineValueBytes + kCrcSize <=
                  kMinThreadScratchBytes);

    // The chunk starting at base: where it ends, and the bytes it copies
    // into buf. At least one entry, so an entry larger than max_bytes still
    // goes out; the largest one an engine can write is well under it. The
    // chunk also ends before the bytes it copies pass scratch_bytes, so buf
    // stays within it and is kept between commits (#384).
    const auto chunk_at = [&](std::size_t base) {
      auto end = base;
      std::size_t inline_total = 0;
      for (std::size_t chunk_bytes = 0;
           end < entries.size() && end - base < max_entries; ++end) {
        const auto &e = entries[end];
        chunk_bytes += record_bytes(e);
        const auto next_inline = inline_total + inline_bytes(e);
        if (end > base &&
            (chunk_bytes > max_bytes || next_inline > scratch_bytes))
          break;
        inline_total = next_inline;
      }
      return std::pair{end, inline_total};
    };
    // Every allocation comes before the first chunk is written: one that
    // threw between chunks would leave the earlier chunks in the file and
    // the logical end past them, behind an append that failed (#517). The
    // largest chunk sizes the scratch, and no chunk grows it after.
    std::size_t most_inline = 0;
    std::size_t most_entries = 0;
    for (std::size_t base = 0; base < entries.size();) {
      const auto [end, inline_total] = chunk_at(base);
      most_inline = std::max(most_inline, inline_total);
      most_entries = std::max(most_entries, end - base);
      base = end;
    }
    // Exactly the largest chunk's bytes: within scratch_bytes, like each
    // chunk.
    buf.reserve(most_inline);
    // An entry adds at most three pieces: a buffer run, an out-of-line
    // value and the run holding its CRC.
    pieces.reserve(3 * most_entries);
    iov.reserve(3 * most_entries);

    for (std::size_t base = 0; base < entries.size();) {
      const auto chunk_end = chunk_at(base).first;
      buf.clear();
      pieces.clear();

      std::size_t total_bytes = 0;
#ifdef BYTECASK_TESTING
      std::size_t serialized = 0;
#endif
      for (std::size_t i = base; i < chunk_end; ++i) {
        const auto &e = entries[i];

#ifdef BYTECASK_TESTING
        to_iovecs();
        testing_fault_injection_append(iov, serialized, total_bytes);
#endif

        offsets_out[i] = logical_end() + static_cast<Offset>(total_bytes);

        std::array<std::byte, kHeaderSize + kCrcSize> hdr_crc;
        write_header_and_crc(hdr_crc, e.sequence, e.entry_type, e.key, e.value);

        const auto from = buf.size();
        put(hdr_crc.data(), kHeaderSize);
        put(e.key.data(), e.key.size());
        if (inline_bytes(e) == record_bytes(e)) {
          put(e.value.data(), e.value.size());
          put(hdr_crc.data() + kHeaderSize, kCrcSize);
          run_to_end(from);
        } else {
          run_to_end(from);
          pieces.push_back({e.value.data(), 0, e.value.size()});
          const auto crc_at = buf.size();
          put(hdr_crc.data() + kHeaderSize, kCrcSize);
          run_to_end(crc_at);
        }

        total_bytes += record_bytes(e);
#ifdef BYTECASK_TESTING
        ++serialized;
#endif
      }
      to_iovecs();

      const auto start = logical_end();
      ensure_zeroed(start + static_cast<Offset>(total_bytes));
#ifdef BYTECASK_TESTING
      FAULT_CACHE_WRITE(fd_, start, total_bytes);
#endif
      const auto written = ::pwritev(fd_, iov.data(), narrow<int>(iov.size()),
                                     narrow<off_t>(start));

#ifdef BYTECASK_TESTING
      FAULT_INJECTION_POST_WRITE(io_data_file_append_partial,
                                 fd_, start, total_bytes);
#endif
      check_write(written, total_bytes, "WritableFileOps::append_entries");

      io_.publish(start, std::span<const ::iovec>{iov});
      advance(static_cast<Offset>(total_bytes));
      base = chunk_end;
    }
  }

  void sync() {
#ifdef BYTECASK_TESTING
    FAULT_INJECTION_SYNC(io_data_file_sync, fd_);
#endif
    if (portable_fdatasync(fd_) != 0) {
      throw std::system_error{errno, std::generic_category(),
                              "WritableFileOps::sync: fdatasync failed"};
    }
#ifdef BYTECASK_TESTING
    FAULT_CACHE_SYNCED(fd_);
#endif
  }

  [[nodiscard]] auto size() const noexcept -> Offset { return logical_end(); }

  // See WritableDataFile::truncate. The logical end comes down before the
  // file does: ftruncate can fail after cutting (ext4 sets the new size, then
  // reports the error of freeing the blocks), and a logical end left past
  // the real end sends readers' over-reads past EOF (#236). Only bytes no
  // reader needs lie past new_size, so lowering first is safe, and if the
  // cut then fails the bytes past the lowered end are garbage either way.
  // A reader that loaded the old end before the store can still over-read
  // past EOF once the cut lands (#246).
  void truncate(Offset new_size) {
    assert(new_size <= logical_end());
    set_logical_end(new_size);
    zeroed_end_ = new_size;
    const auto rc = ::ftruncate(fd_, narrow<off_t>(new_size));
    const auto err = errno;
#ifdef BYTECASK_TESTING
    // An ftruncate that cut the file and then reported an error. It stands
    // in for ftruncate's result, so it fires where a real error would: an
    // end lowered only after the check would still be stale here.
    FAULT_INJECTION_POST_WRITE(io_resume_truncate, fd_, new_size, 0);
#endif
    if (rc != 0) {
      throw std::system_error{err, std::system_category(),
                              "WritableFileOps::truncate: ftruncate failed"};
    }
  }

  // Keeps the file zero-filled ahead of the write cursor: before an append
  // ends at write_end, zeros are written from zeroed_end_ up to the next
  // kZeroFillChunkBytes boundary, never past capacity_ (an oversize entry
  // beyond it gets exactly what it needs). capacity_ == 0 turns this off —
  // tests and tooling that reopen files they wrote expect exact sizes.
  // Extents that were only allocated (fallocate) are *unwritten*; the
  // first write into each block converts
  // one, a journaled metadata change every fdatasync then waits for — on
  // ext4 roughly doubling the cost of each commit. Writing zeros converts a
  // whole chunk at once: the commit that crosses into a new chunk flushes
  // it (one journal commit, ~30 ms for 4 MiB on an SSD), and every other
  // commit in the chunk is a pure data flush. The zeros are not synced
  // here; the next sync covers them. A 1 MiB scratch buffer is enough,
  // since the cost is the page-cache memcpy, not the call count.
  void ensure_zeroed(Offset write_end) {
    if (capacity_ == 0 || write_end <= zeroed_end_) return;
    const auto chunk_end = (write_end + kZeroFillChunkBytes - 1) /
                           kZeroFillChunkBytes * kZeroFillChunkBytes;
    const auto target =
        std::max(write_end, std::min<Offset>(chunk_end, capacity_));
    static constexpr std::size_t kBuf = 1024 * 1024;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
    // TLS: process — constant zeros.
    thread_local const std::vector<std::byte> zeros(kBuf, std::byte{0});
#pragma clang diagnostic pop
    for (auto off = zeroed_end_; off < target;) {
      const auto len = std::min<Offset>(kBuf, target - off);
#ifdef BYTECASK_TESTING
      FAULT_CACHE_WRITE(fd_, off, len);
#endif
      check_write(::pwrite(fd_, zeros.data(), len, narrow<off_t>(off)), len,
                  "WritableFileOps::ensure_zeroed");
      off += len;
    }
    zeroed_end_ = target;
  }

  // See WritableDataFile::shrink_to_fit. ftruncate + fdatasync: the size
  // change is metadata fdatasync is required to persist.
  void shrink_to_fit() {
    if (::ftruncate(fd_, narrow<off_t>(logical_end())) != 0) {
      throw std::system_error{errno, std::generic_category(),
                              "WritableFileOps::shrink_to_fit: ftruncate failed"};
    }
    if (portable_fdatasync(fd_) != 0) {
      throw std::system_error{errno, std::generic_category(),
                              "WritableFileOps::shrink_to_fit: fdatasync failed"};
    }
#ifdef BYTECASK_TESTING
    FAULT_CACHE_SYNCED(fd_);
#endif
    zeroed_end_ = logical_end();
  }

  // Adopts the file's current length as both logical and physical end, and
  // fills the first chunk of a fresh file so its first commits are cheap.
  void adopt(Offset file_size, std::size_t capacity) {
    set_logical_end(file_size);
    zeroed_end_ = file_size;
    capacity_ = capacity;
    if (file_size == 0 && capacity > 0) ensure_zeroed(1);
  }

  // See DataFile::read_raw. Bounded by the logical end, so the zero-filled
  // tail past it is never returned.
  [[nodiscard]] auto read_raw(Offset offset, std::span<std::byte> dst) const
      -> std::size_t {
#ifdef BYTECASK_TESTING
    // A read of the active file that fails — what resume() must rethrow
    // rather than mistake for the end of the file.
    FAULT_INJECTION(io_data_file_scan);
#endif
    const auto n = bytes_below(offset, dst.size(), logical_end());
    pread_exact(fd_, offset, dst.first(n));
    return n;
  }

#ifdef BYTECASK_TESTING
  // Before each entry of a chunk: an injected append failure writes the
  // entries serialized so far (iov_buf covers exactly them) and advances
  // over them if that write completes, as a crash mid-batch would leave it.
  void testing_fault_injection_append(std::span<const ::iovec> iov_buf,
                                      std::size_t serialized,
                                      std::size_t byte_count) {
    try {
      FAULT_INJECTION(io_data_file_append);
    } catch (...) {
      if (serialized > 0) {
        const auto written =
            ::pwritev(fd_, iov_buf.data(), narrow<int>(iov_buf.size()),
                      narrow<off_t>(logical_end()));
        if (written == narrow<ssize_t>(byte_count)) {
          advance(static_cast<Offset>(byte_count));
        }
      }
      throw;
    }
  }
#endif
};

#ifndef __EMSCRIPTEN__
// Neither mmap-backed file exists in the WASM build. Emscripten's mmap copies
// the file into linear memory when it is mapped, so a mapping never sees a
// later write, and a reader would take stale bytes for the record. The engine
// refuses IoBackend::Mmap there; without these classes nothing else can
// construct one by mistake either.

// ---------------------------------------------------------------------------
// WritableMmapDataFile — mmap-backed writable data file.
//
// Maps the file at a fixed capacity with MAP_SHARED; the file itself is
// zero-filled in chunks ahead of the write cursor (WritableFileOps::
// ensure_zeroed), so pages past zeroed_end_ are mapped but never touched.
// Writes go through pwritev; reads come from the mmap region (zero syscalls).
// When a read offset falls beyond the mmap region (rare: file grew past the
// pre-allocated size in degraded mode), reads fall back to pread.
//
// The mapping is established once, in the constructor, and unmapped once, in
// the destructor: its address is stable for the object's whole life, so a
// reader holding a span into it can never be left with a stale address.
// mmap_end_ is the only mutable part — the prefix of the mapping still backed
// by the file. truncate() lowers it so reads at or past the new end take the
// pread path (a clean short-read error) instead of faulting on a page beyond
// EOF.
//
// Thread safety: NOT thread-safe for writes (external synchronization required).
// Concurrent reads are safe: readers only access offsets published in the
// key directory after pwritev + fdatasync.
export class WritableMmapDataFile : public WritableDataFile {
public:
  [[nodiscard]] static auto create(std::filesystem::path path,
                                   std::size_t capacity,
                                   bool exclusive = false)
      -> std::shared_ptr<WritableDataFile> {
    return std::shared_ptr<WritableDataFile>(
        new WritableMmapDataFile{std::move(path), capacity, exclusive});
  }

  ~WritableMmapDataFile() override;

  [[nodiscard]] auto append_entry(std::uint64_t sequence, EntryType entry_type,
                            std::span<const std::byte> key,
                            std::span<const std::byte> value) -> Offset override {
    return ops_.append_entry(sequence, entry_type, key, value);
  }

  void append_entries(std::span<const DataEntryView> entries,
                      std::span<Offset> offsets_out,
                      std::size_t scratch_bytes) override {
    ops_.append_entries(entries, offsets_out, scratch_bytes);
  }

  [[nodiscard]] auto read_raw(Offset offset, std::span<std::byte> dst) const
      -> std::size_t override {
    return ops_.read_raw(offset, dst);
  }

  void read_value(Offset offset, std::uint16_t key_size,
                  std::uint32_t value_size, bool verify,
                  std::vector<std::byte> &io_buf,
                  std::vector<std::byte> &out) const override {
    if (verify) {
      auto view = read_entry_with_key_size(offset, key_size, value_size, io_buf);
      out.assign(view.value.begin(), view.value.end());
    } else {
      const auto val_offset = offset + kHeaderSize + key_size;
      if (val_offset + value_size <= mmap_end()) {
        auto *base = mmap_base_ + val_offset;
        out.assign(base, base + value_size);
      } else {
        out.resize(value_size);
        pread_exact(ops_.fd_, val_offset, out);
      }
    }
  }

  [[nodiscard]] auto lend_record(Offset offset, std::uint32_t value_size_hint,
                                 bool verify, std::vector<std::byte> &io_buf,
                                 FrameLease &lease) const
      -> DataEntryView override {
    lease.reset();
    // The mapping spans the zero-filled capacity: bounded by the logical end
    // too, so a record that does not fit below it fails as on every other
    // back-end instead of reading zeros as a record.
    const auto bound = std::min<Offset>(mmap_end(), ops_.logical_end());
    if (offset + kHeaderSize <= bound) {
      const auto hdr = bytecask::read_header(
          std::span<const std::byte>{mmap_base_ + offset, kHeaderSize});
      const auto total = record_bytes(hdr);
      if (offset + total <= bound)
        return record_view({mmap_base_ + offset, total}, hdr, verify);
    }
    // Past the mapped extent (a file that grew since it was mapped), or past
    // the logical end, which fetch_record refuses.
    return fetch_record(path(), offset, value_size_hint, ops_.logical_end(), verify,
                        io_buf, [this](Offset at, std::size_t len,
                                       std::byte *dst) {
                          return pread_upto(ops_.fd_, at, {dst, len});
                        });
  }

  void sync() override { ops_.sync(); }

  [[nodiscard]] auto size() const noexcept -> Offset override {
    return ops_.size();
  }

  // Called by resume() while reads stay lock-free, so the mapping must not be
  // disturbed: a reader can be holding a span into it (EntryIterator hands
  // spans out until the next operator++). The mapping is left alone and only
  // mmap_end_ moves down — every published offset lies below new_size by
  // construction, and anything at or past it now takes the pread path.
  // Lowered before the file is cut, like the logical end, so an ftruncate
  // that cuts and then fails cannot leave mapped pages past EOF readable.
  void truncate(Offset new_size) override {
    set_mmap_end(new_size);
    ops_.truncate(new_size);
  }

  // Like truncate(), this never touches the mapping — see the class comment.
  void shrink_to_fit() override {
    ops_.shrink_to_fit();
    set_mmap_end(ops_.size());
  }

private:
  WritableMmapDataFile(std::filesystem::path path, std::size_t capacity,
                       bool exclusive)
      : WritableDataFile{std::move(path)} {
    ops_.fd_ = ::open(path_.c_str(),
                      O_RDWR | O_CREAT | O_CLOEXEC | (exclusive ? O_EXCL : 0),
                      0644);
    if (ops_.fd_ == -1) {
      // Only O_EXCL reports EEXIST, so this is an exclusive create.
      if (errno == EEXIST) panic_on_reused_path(path_);
      throw std::system_error{
          errno, std::generic_category(),
          std::format("WritableMmapDataFile: cannot open '{}'", path_.string())};
    }
#ifndef __APPLE__
    ::posix_fadvise(ops_.fd_, 0, 0, POSIX_FADV_RANDOM);
#endif
    ops_.adopt(std::filesystem::file_size(path_), capacity);
    if (capacity > 0) {
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      auto *ptr = ::mmap(nullptr, capacity, PROT_READ, MAP_SHARED, ops_.fd_, 0);
      if (ptr == MAP_FAILED) {
        throw std::system_error{errno, std::generic_category(),
                                "WritableMmapDataFile: mmap failed"};
      }
      mmap_base_ = static_cast<std::byte *>(ptr);
      mmap_len_ = capacity;
      mmap_end_.store(capacity, std::memory_order_release);
      ::madvise(mmap_base_, mmap_len_, MADV_RANDOM);
    }
  }

  WritableFileOps<PreadIo> ops_;
  std::byte *mmap_base_{nullptr};
  std::size_t mmap_len_{0};   // mapped length — fixed after construction
  // Upper bound for mapping-served reads; past it, reads take the pread path.
  // Not the file's length — a fresh mapping spans the whole capacity while the
  // file is only zero-filled ahead of the write cursor. What holds is that
  // every path shrinking the file lowers this with it. Read on the lock-free
  // read path while truncate() lowers it, so it is atomic.
  std::atomic<std::size_t> mmap_end_{0};

  [[nodiscard]] auto mmap_end() const noexcept -> std::size_t {
    return mmap_end_.load(std::memory_order_acquire);
  }

  // The file just shrank to file_size: clamp the readable prefix to it.
  void set_mmap_end(Offset file_size) noexcept {
    mmap_end_.store(std::min(mmap_len_, static_cast<std::size_t>(file_size)),
                    std::memory_order_release);
  }

  [[nodiscard]] auto read_entry_with_key_size(
      Offset offset, std::uint16_t key_size, std::uint32_t value_size,
      std::vector<std::byte> &io_buf) const -> DataEntryView {
    const auto total = kHeaderSize + key_size + value_size + kCrcSize;
    if (offset + total <= mmap_end()) {
      std::span<const std::byte> raw{mmap_base_ + offset, total};
      const auto header = parse_header_and_verify(raw);
      auto body = raw.subspan(kHeaderSize);
      return DataEntryView{
          .sequence = header.sequence,
          .entry_type = header.entry_type,
          .key = body.subspan(0, key_size),
          .value = body.subspan(key_size, value_size),
      };
    }
    io_buf.resize(total);
    pread_exact(ops_.fd_, offset, io_buf);
    std::span<const std::byte> raw = io_buf;
    const auto header = parse_header_and_verify(raw);
    auto body = raw.subspan(kHeaderSize);
    return DataEntryView{
        .sequence = header.sequence,
        .entry_type = header.entry_type,
        .key = body.subspan(0, key_size),
        .value = body.subspan(key_size, value_size),
    };
  }
};

WritableMmapDataFile::~WritableMmapDataFile() {
  if (mmap_base_) {
    ::munmap(mmap_base_, mmap_len_);
  }
  if (ops_.fd_ != -1) {
    ::close(ops_.fd_);
  }
}
#endif  // __EMSCRIPTEN__

// ---------------------------------------------------------------------------
// WritablePosixFile — pwritev-based writable data file.
//
// Writes go through pwritev; point reads go through the Io policy. The two
// instantiations below are the writable back-ends:
//
//   WritablePosixDataFile       PreadIo — one pread per point read. The only
//                               writable back-end on platforms without mmap
//                               (Emscripten), and the default elsewhere.
//   WritableBufferPoolDataFile  PoolIo  — appends land in the buffer pool and
//                               point reads are served from it.
//
// Thread safety: NOT thread-safe for writes (external synchronization required).
// Concurrent reads are safe: readers only access offsets published in the
// key directory after pwritev + fdatasync.
export template <typename Io>
class WritablePosixFile : public WritableDataFile {
public:
  [[nodiscard]] static auto create(std::filesystem::path path,
                                   std::size_t capacity,
                                   bool exclusive = false, Io io = Io{})
      -> std::shared_ptr<WritableDataFile> {
    return std::shared_ptr<WritablePosixFile>(new WritablePosixFile{
        std::move(path), capacity, exclusive, std::move(io)});
  }

  ~WritablePosixFile() override {
    if (ops_.fd_ != -1) {
      ::close(ops_.fd_);
    }
  }

  [[nodiscard]] auto append_entry(std::uint64_t sequence, EntryType entry_type,
                            std::span<const std::byte> key,
                            std::span<const std::byte> value) -> Offset override {
    return ops_.append_entry(sequence, entry_type, key, value);
  }

  void append_entries(std::span<const DataEntryView> entries,
                      std::span<Offset> offsets_out,
                      std::size_t scratch_bytes) override {
    ops_.append_entries(entries, offsets_out, scratch_bytes);
  }

  [[nodiscard]] auto read_raw(Offset offset, std::span<std::byte> dst) const
      -> std::size_t override {
    return ops_.read_raw(offset, dst);
  }

  void read_value(Offset offset, std::uint16_t key_size,
                  std::uint32_t value_size, bool verify,
                  std::vector<std::byte> &io_buf,
                  std::vector<std::byte> &out) const override {
    if constexpr (Io::kResident) {
      if (ops_.io_.read_value(offset, key_size, value_size, verify,
                              ops_.logical_end(), out)) {
        return;
      }
    }
    if (verify) {
      auto view = read_entry_with_key_size(offset, key_size, value_size, io_buf);
      out.assign(view.value.begin(), view.value.end());
    } else {
      const auto val_offset = offset + kHeaderSize + key_size;
      out.resize(value_size);
      fetch(val_offset, value_size, out.data());
    }
  }

  [[nodiscard]] auto lend_record(Offset offset, std::uint32_t value_size_hint,
                                 bool verify, std::vector<std::byte> &io_buf,
                                 FrameLease &lease) const
      -> DataEntryView override {
    if constexpr (Io::kResident) {
      if (auto lent =
              ops_.io_.lend(offset, verify, ops_.logical_end(), lease)) {
        return *lent;
      }
    }
    lease.reset();
    const auto read = [&] {
      return fetch_record(path(), offset, value_size_hint, ops_.logical_end(),
                          verify, io_buf,
                          [this](Offset at, std::size_t len, std::byte *dst) {
                            return fetch_upto(at, len, dst);
                          });
    };
#ifdef BYTECASK_TESTING
    if constexpr (!Io::kResident)
      return diagnose_fd_read(ops_.fd_, path(), offset, "writable", read);
#endif
    return read();
  }

  void sync() override { ops_.sync(); }

  [[nodiscard]] auto size() const noexcept -> Offset override {
    return ops_.size();
  }

  void truncate(Offset new_size) override { ops_.truncate(new_size); }

  void shrink_to_fit() override { ops_.shrink_to_fit(); }

private:
  WritablePosixFile(std::filesystem::path path, std::size_t capacity,
                    bool exclusive, Io io)
      : WritableDataFile{std::move(path)}, ops_{std::move(io)} {
    ops_.fd_ = ::open(path_.c_str(),
                      O_RDWR | O_CREAT | O_CLOEXEC | (exclusive ? O_EXCL : 0),
                      0644);
    if (ops_.fd_ == -1) {
      // Only O_EXCL reports EEXIST, so this is an exclusive create.
      if (errno == EEXIST) panic_on_reused_path(path_);
      throw std::system_error{
          errno, std::generic_category(),
          std::format("WritablePosixFile: cannot open '{}'", path_.string())};
    }
#ifndef __APPLE__
    ::posix_fadvise(ops_.fd_, 0, 0, POSIX_FADV_RANDOM);
#endif
    ops_.adopt(std::filesystem::file_size(path_), capacity);
  }

  WritableFileOps<Io> ops_;

  // Point reads of the active file, answered by the back-end's policy. Its
  // logical end moves with every append, so it is passed per call.
  [[nodiscard]] auto fetch_upto(Offset offset, std::size_t len,
                                std::byte *dst) const -> std::size_t {
    return ops_.io_.fetch_upto(ops_.fd_, offset, len, ops_.logical_end(), dst);
  }
  void fetch(Offset offset, std::size_t len, std::byte *dst) const {
    const auto got = fetch_upto(offset, len, dst);
    if (got < len) throw_short_read(offset, len, got);
  }

  [[nodiscard]] auto read_entry_with_key_size(Offset offset,
                                              std::uint16_t key_size,
                                              std::uint32_t value_size,
                                              std::vector<std::byte> &io_buf) const
      -> DataEntryView {
    const auto total = kHeaderSize + key_size + value_size + kCrcSize;
    io_buf.resize(total);
    fetch(offset, total, io_buf.data());
    const auto header = parse_header_and_verify(io_buf);
    auto body = std::span<const std::byte>{io_buf}.subspan(kHeaderSize);
    return DataEntryView{
        .sequence = header.sequence,
        .entry_type = header.entry_type,
        .key = body.subspan(0, key_size),
        .value = body.subspan(key_size, value_size),
    };
  }
};

// The writable back-ends. Each names its I/O policy once; nothing downstream
// branches on which one it holds.
export using WritablePosixDataFile = WritablePosixFile<PreadIo>;
export using WritableBufferPoolDataFile = WritablePosixFile<PoolIo>;

// The size of the sealed file behind fd, which every read of it is bounded
// by. A failed fstat closes fd and throws: taken as an empty file it would
// seal a file none of whose records can be read, and whose hint, written from
// it, indexes nothing.
// A file's size is an Offset, not a size_t: a data file can be 4 GiB, which
// a 32-bit size_t (the WASM build) would wrap to 0 and every reader would see
// as empty.
[[nodiscard]] inline auto sealed_file_size(int fd,
                                           const std::filesystem::path &path)
    -> Offset {
  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    const auto err = errno;
    ::close(fd);
    throw std::system_error{
        err, std::generic_category(),
        std::format("sealed_file_size: cannot stat '{}'", path.string())};
  }
  return narrow<Offset>(st.st_size);
}

// ---------------------------------------------------------------------------
// ReadOnlyPosixDataFile — pread-based read-only data file.
//
// Used on platforms without mmap (Emscripten) or for empty files where mmap
// is not possible. All reads go through pread syscalls.
export class ReadOnlyPosixDataFile : public DataFile {
public:
  [[nodiscard]] static auto openForRead(std::filesystem::path path)
      -> std::shared_ptr<ReadOnlyPosixDataFile> {
    auto fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
      throw std::system_error{
          errno, std::generic_category(),
          std::format("ReadOnlyPosixDataFile: cannot open '{}'",
                      path.string())};
    }
    const auto file_size = sealed_file_size(fd, path);
    return std::shared_ptr<ReadOnlyPosixDataFile>(
        new ReadOnlyPosixDataFile{std::move(path), fd, file_size});
  }

  ~ReadOnlyPosixDataFile() override;

  [[nodiscard]] auto read_raw(Offset offset, std::span<std::byte> dst) const
      -> std::size_t override {
    const auto n = bytes_below(offset, dst.size(), file_size_);
    pread_exact(fd_, offset, dst.first(n));
    return n;
  }

  void read_value(Offset offset, std::uint16_t key_size,
                  std::uint32_t value_size, bool verify,
                  std::vector<std::byte> &io_buf,
                  std::vector<std::byte> &out) const override {
    if (verify) {
      auto view = read_entry_with_key_size(offset, key_size, value_size, io_buf);
      out.assign(view.value.begin(), view.value.end());
    } else {
      const auto val_offset = offset + kHeaderSize + key_size;
      out.resize(value_size);
      pread_exact(fd_, val_offset, out);
    }
  }

  [[nodiscard]] auto lend_record(Offset offset, std::uint32_t value_size_hint,
                                 bool verify, std::vector<std::byte> &io_buf,
                                 FrameLease &lease) const
      -> DataEntryView override {
    lease.reset();
    const auto read = [&] {
      return fetch_record(path(), offset, value_size_hint, file_size_, verify,
                          io_buf,
                          [this](Offset at, std::size_t len, std::byte *dst) {
                            pread_exact(fd_, at, {dst, len});
                            return len;
                          });
    };
#ifdef BYTECASK_TESTING
    return diagnose_fd_read(fd_, path(), offset, "sealed", read);
#else
    return read();
#endif
  }

  [[nodiscard]] auto size() const noexcept -> Offset override {
    return file_size_;
  }

private:
  ReadOnlyPosixDataFile(std::filesystem::path path, int fd, Offset file_size)
      : DataFile{std::move(path)}, fd_{fd}, file_size_{file_size} {}

  int fd_;
  Offset file_size_;

  [[nodiscard]] auto read_entry_with_key_size(Offset offset,
                                              std::uint16_t key_size,
                                              std::uint32_t value_size,
                                              std::vector<std::byte> &io_buf) const
      -> DataEntryView {
    const auto total = kHeaderSize + key_size + value_size + kCrcSize;
    io_buf.resize(total);
    pread_exact(fd_, offset, io_buf);
    const auto header = parse_header_and_verify(io_buf);
    auto body = std::span<const std::byte>{io_buf}.subspan(kHeaderSize);
    return DataEntryView{
        .sequence = header.sequence,
        .entry_type = header.entry_type,
        .key = body.subspan(0, key_size),
        .value = body.subspan(key_size, value_size),
    };
  }
};

ReadOnlyPosixDataFile::~ReadOnlyPosixDataFile() {
  if (fd_ != -1) {
    ::close(fd_);
  }
}

#ifndef __EMSCRIPTEN__  // see WritableMmapDataFile
// ---------------------------------------------------------------------------
// ReadOnlyMmapDataFile — mmap-backed read-only data file.
//
// Created from sealed data files. All reads are served directly from the
// memory-mapped region with no syscall overhead. The file must be non-empty.
export class ReadOnlyMmapDataFile : public DataFile {
public:
  [[nodiscard]] static auto openForRead(std::filesystem::path path)
      -> std::shared_ptr<ReadOnlyMmapDataFile> {
    auto fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
      throw std::system_error{
          errno, std::generic_category(),
          std::format("ReadOnlyMmapDataFile: cannot open '{}'",
                      path.string())};
    }

    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size == 0) {
      ::close(fd);
      throw std::system_error{
          errno, std::generic_category(),
          std::format("ReadOnlyMmapDataFile: file empty or fstat failed '{}'",
                      path.string())};
    }

    auto mmap_size = static_cast<std::size_t>(st.st_size);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *ptr = ::mmap(nullptr, mmap_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (ptr == MAP_FAILED) {
      ::close(fd);
      throw std::system_error{
          errno, std::generic_category(),
          std::format("ReadOnlyMmapDataFile: mmap failed '{}'",
                      path.string())};
    }
    auto *mmap_base = static_cast<std::byte *>(ptr);
    ::madvise(mmap_base, mmap_size, MADV_RANDOM);

    return std::shared_ptr<ReadOnlyMmapDataFile>(
        new ReadOnlyMmapDataFile{std::move(path), fd, mmap_base, mmap_size});
  }

  ~ReadOnlyMmapDataFile() override;

  [[nodiscard]] auto read_raw(Offset offset, std::span<std::byte> dst) const
      -> std::size_t override {
    const auto n = bytes_below(offset, dst.size(), mmap_size_);
    if (n > 0) std::memcpy(dst.data(), mmap_base_ + offset, n);
    return n;
  }

  void read_value(Offset offset, std::uint16_t key_size,
                  std::uint32_t value_size, bool verify,
                  [[maybe_unused]] std::vector<std::byte> &io_buf,
                  std::vector<std::byte> &out) const override {
    if (verify) {
      auto view = read_entry_with_key_size(offset, key_size, value_size);
      out.assign(view.value.begin(), view.value.end());
    } else {
      const auto val_offset = offset + kHeaderSize + key_size;
      assert(val_offset + value_size <= mmap_size_);
      auto *base = mmap_base_ + val_offset;
      out.assign(base, base + value_size);
    }
  }

  [[nodiscard]] auto lend_record(Offset offset,
                                 std::uint32_t /*value_size_hint*/,
                                 bool verify,
                                 std::vector<std::byte> & /*io_buf*/,
                                 FrameLease &lease) const
      -> DataEntryView override {
    lease.reset();
    if (offset + kHeaderSize > mmap_size_)
      throw_header_past_end(path(), offset, mmap_size_);
    const auto hdr = read_header(offset);
    const auto total = record_bytes(hdr);
    if (offset + total > mmap_size_)
      throw_record_past_end(path(), offset, hdr, mmap_size_);
    return record_view({mmap_base_ + offset, total}, hdr, verify);
  }

  [[nodiscard]] auto size() const noexcept -> Offset override {
    return static_cast<Offset>(mmap_size_);
  }

private:
  ReadOnlyMmapDataFile(std::filesystem::path path, int fd,
                       std::byte *mmap_base, std::size_t mmap_size)
      : DataFile{std::move(path)}, fd_{fd},
        mmap_base_{mmap_base}, mmap_size_{mmap_size} {}

  int fd_;
  std::byte *mmap_base_;
  std::size_t mmap_size_;

  [[nodiscard]] auto read_header(Offset offset) const -> EntryHeader {
    assert(offset + kHeaderSize <= mmap_size_);
    return bytecask::read_header(std::span{mmap_base_ + offset, kHeaderSize});
  }

  [[nodiscard]] auto read_entry_with_key_size(Offset offset,
                                              std::uint16_t key_size,
                                              std::uint32_t value_size) const
      -> DataEntryView {
    const auto total = kHeaderSize + key_size + value_size + kCrcSize;
    assert(offset + total <= mmap_size_);
    std::span<const std::byte> raw{mmap_base_ + offset, total};
    const auto header = parse_header_and_verify(raw);
    auto body = raw.subspan(kHeaderSize);
    return DataEntryView{
        .sequence = header.sequence,
        .entry_type = header.entry_type,
        .key = body.subspan(0, key_size),
        .value = body.subspan(key_size, value_size),
    };
  }
};

ReadOnlyMmapDataFile::~ReadOnlyMmapDataFile() {
  ::munmap(mmap_base_, mmap_size_);
  if (fd_ != -1) {
    ::close(fd_);
  }
}
#endif  // __EMSCRIPTEN__

// Releases page-cache residency of a file or part of it. Linux only: macOS has no
// posix_fadvise, and its buffered reads have no per-file drop — the direct
// descriptor there uses F_NOCACHE instead, so the residency this releases
// on Linux is simply never built up on macOS.
// [offset, offset + len), or the whole file with the defaults.
inline void drop_page_cache(int fd, Offset offset = 0,
                            std::size_t len = 0) noexcept {
#ifndef __APPLE__
  ::posix_fadvise(fd, narrow<off_t>(offset), narrow<off_t>(len),
                  POSIX_FADV_DONTNEED);
#else
  (void)fd;
  (void)offset;
  (void)len;
#endif
}

// ---------------------------------------------------------------------------
// ReadOnlyBufferPoolDataFile — sealed file served through the buffer pool.
//
// Byte fetching goes to BufferPool::read_at; parsing and CRC verification use
// the same free functions as every other back-end, so the decoded result is
// identical by construction. The pool is owned by the DB and outlives every
// file registered with it. Frames are keyed by the file's serial, from the
// FileId the caller reserves before opening the file.
export class ReadOnlyBufferPoolDataFile : public DataFile {
public:
  [[nodiscard]] static auto openForRead(std::filesystem::path path,
                                        std::uint64_t file_key,
                                        std::shared_ptr<BufferPool> pool)
      -> std::shared_ptr<ReadOnlyBufferPoolDataFile> {
    auto fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
      throw std::system_error{
          errno, std::generic_category(),
          std::format("ReadOnlyBufferPoolDataFile: cannot open '{}'",
                      path.string())};
    }
    const auto file_size = sealed_file_size(fd, path);

    int direct_fd = -1;
    if (pool->direct_io()) {
      direct_fd = open_uncached(path, file_size);
      if (direct_fd == -1) {
        pool->note_direct_io_fallback();
      } else {
        // Fills no longer come from the page cache, so the residency this
        // file built up while it was the active file is pure waste from here
        // on. It was fdatasync'd before it was sealed, so the pages are clean
        // and this is a release, not a discard of unwritten data.
        drop_page_cache(fd);
      }
    }
    return std::shared_ptr<ReadOnlyBufferPoolDataFile>(
        new ReadOnlyBufferPoolDataFile{std::move(path), fd, direct_fd,
                                       file_size, file_key, std::move(pool)});
  }

  ~ReadOnlyBufferPoolDataFile() override;

  // Under direct I/O the page cache a sweep pulls in serves nothing
  // afterwards — point reads come from frames — so each chunk is given back
  // as soon as it is copied out. The buffered fallback keeps its cache: there
  // it IS the fill path.
  [[nodiscard]] auto read_raw(Offset offset, std::span<std::byte> dst) const
      -> std::size_t override {
    const auto n = bytes_below(offset, dst.size(), file_size_);
    fetch(offset, n, dst.data(), Source::Bypass);
    if (direct_fd_ != -1) drop_page_cache(fd_, offset, n);
    return n;
  }

  void read_value(Offset offset, std::uint16_t key_size,
                  std::uint32_t value_size, bool verify,
                  std::vector<std::byte> &io_buf,
                  std::vector<std::byte> &out) const override {
    if (read_value_from_pool(*pool_, file_key_, file_size_, offset, key_size,
                             value_size, verify, out)) {
      return;
    }
    if (verify) {
      auto view = read_entry_with_key_size(offset, key_size, value_size,
                                           io_buf, Source::Pool);
      out.assign(view.value.begin(), view.value.end());
    } else {
      const auto val_offset = offset + kHeaderSize + key_size;
      out.resize(value_size);
      fetch(val_offset, value_size, out.data(), Source::Pool);
    }
  }

  // One frame lookup for a record inside one resident frame; otherwise the
  // record is copied through the pool, which fills what is missing.
  [[nodiscard]] auto lend_record(Offset offset, std::uint32_t value_size_hint,
                                 bool verify, std::vector<std::byte> &io_buf,
                                 FrameLease &lease) const
      -> DataEntryView override {
    if (auto lent = lend_from_pool(*pool_, file_key_, file_size_, offset,
                                   verify, lease)) {
      return *lent;
    }
    lease.reset();
    return fetch_record(path(), offset, value_size_hint, file_size_, verify, io_buf,
                        [this](Offset at, std::size_t len, std::byte *dst) {
                          fetch(at, len, dst, Source::Pool);
                          return len;
                        });
  }

  [[nodiscard]] auto size() const noexcept -> Offset override {
    return file_size_;
  }

private:
  ReadOnlyBufferPoolDataFile(std::filesystem::path path, int fd,
                             int direct_fd, Offset file_size,
                             std::uint64_t file_key,
                             std::shared_ptr<BufferPool> pool)
      : DataFile{std::move(path)}, fd_{fd}, direct_fd_{direct_fd},
        file_size_{file_size}, file_key_{file_key}, pool_{std::move(pool)} {}


  int fd_;
  int direct_fd_;  // -1: no uncached reads here; fills go through fd_
  Offset file_size_;
  std::uint64_t file_key_;  // the file's serial
  // Shared so the pool outlives every file that lends spans into it.
  std::shared_ptr<BufferPool> pool_;

  // Point reads go through the pool; sweeps deliberately do not. read_raw() sweeps
  // a whole file once — vacuum, hint generation, create_manifest — and
  // admitting those frames would flush the working set on every vacuum pass
  // (design §7). Making the source an explicit argument means a new read path
  // has to choose rather than inherit whichever default was nearest.
  enum class Source { Pool, Bypass };

  void fetch(Offset offset, std::size_t len, std::byte *dst,
             Source source) const {
    if (source == Source::Pool) {
      pool_->read_at(file_key_, PoolFile{.buffered = fd_, .direct = direct_fd_, .sealed = true},
                     offset, len, file_size_, dst);
      return;
    }
    pread_exact(fd_, offset, {dst, len});
  }

  [[nodiscard]] auto read_entry_with_key_size(
      Offset offset, std::uint16_t key_size, std::uint32_t value_size,
      std::vector<std::byte> &io_buf, Source source) const -> DataEntryView {
    const auto total = kHeaderSize + key_size + value_size + kCrcSize;
    io_buf.resize(total);
    fetch(offset, total, io_buf.data(), source);
    const auto header = parse_header_and_verify(io_buf);
    auto body = std::span<const std::byte>{io_buf}.subspan(kHeaderSize);
    return DataEntryView{
        .sequence = header.sequence,
        .entry_type = header.entry_type,
        .key = body.subspan(0, key_size),
        .value = body.subspan(key_size, value_size),
    };
  }
};

ReadOnlyBufferPoolDataFile::~ReadOnlyBufferPoolDataFile() {
  if (direct_fd_ != -1) {
    ::close(direct_fd_);
  }
  if (fd_ != -1) {
    ::close(fd_);
  }
}

// Every IoBackend::BufferPool file needs the DB's pool: falling back to pread
// would make the configured bound quietly meaningless, which is the whole
// point of the subsystem.
[[nodiscard]] inline auto require_pool(std::shared_ptr<BufferPool> pool,
                                       const char *who)
    -> std::shared_ptr<BufferPool> {
  if (pool == nullptr) {
    throw std::logic_error{
        std::format("{}: IoBackend::BufferPool requires a pool", who)};
  }
  return pool;
}

// The back-end for a file that is not an engine file yet — vacuum's staging
// copy. It has no engine id, so no serial to key pool frames by (one is
// reserved only once the copy is complete), so it is written like a Pread file and enters the pool
// when it is reopened for read under its final name.
export [[nodiscard]] inline auto stagingBackend(IoBackend backend) noexcept
    -> IoBackend {
  return backend == IoBackend::BufferPool ? IoBackend::Pread : backend;
}

// The file carries id, when given, for its whole life (DataFile::id_lease):
// every DataFile the engine opens for a file shares the file's FileId.
template <typename F>
[[nodiscard]] auto with_id(std::shared_ptr<F> file,
                           std::shared_ptr<const FileId> id)
    -> std::shared_ptr<F> {
  if (id) file->adopt_id(std::move(id));
  return file;
}

// The read-only DataFile for the selected back-end, holding id when given.
// Callers go through openDataFileForRead or openUnregisteredDataFileForRead.
[[nodiscard]] inline auto open_data_file_for_read(
    std::filesystem::path path, IoBackend backend,
    std::shared_ptr<BufferPool> pool, std::shared_ptr<const FileId> id)
    -> std::shared_ptr<DataFile> {
  if (backend == IoBackend::BufferPool) {
    const auto key = checked_id(id, "openDataFileForRead").serial();
    return with_id<DataFile>(
        ReadOnlyBufferPoolDataFile::openForRead(
            std::move(path), key,
            require_pool(std::move(pool), "openDataFileForRead")),
        std::move(id));
  }
#ifndef __EMSCRIPTEN__
  if (backend == IoBackend::Mmap) {
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0 && st.st_size > 0) {
      return with_id<DataFile>(ReadOnlyMmapDataFile::openForRead(std::move(path)),
                               std::move(id));
    }
  }
#endif
  return with_id<DataFile>(ReadOnlyPosixDataFile::openForRead(std::move(path)),
                           std::move(id));
}

// Opens a file the engine registers under id, which the file holds for its
// life: the id comes back only once every DataFile for it is gone
// (bytecask.file_id). id is required on every back-end, so no engine file
// can be opened without one. BufferPool also needs the DB's pool; its frames
// are keyed by the id's serial.
export [[nodiscard]] inline auto openDataFileForRead(
    std::filesystem::path path, IoBackend backend,
    std::shared_ptr<BufferPool> pool, std::shared_ptr<const FileId> id)
    -> std::shared_ptr<DataFile> {
  (void)checked_id(id, "openDataFileForRead");
  return open_data_file_for_read(std::move(path), backend, std::move(pool),
                                 std::move(id));
}

// Opens a file the engine does not register: one recovery compares, or one a
// test or tool reads. It holds no id, so it cannot go through the buffer
// pool, whose frames are keyed by an id's serial.
export [[nodiscard]] inline auto openUnregisteredDataFileForRead(
    std::filesystem::path path, IoBackend backend = IoBackend::Pread)
    -> std::shared_ptr<DataFile> {
  if (backend == IoBackend::BufferPool)
    throw std::logic_error{
        "openUnregisteredDataFileForRead: the buffer pool needs a file id"};
  return open_data_file_for_read(std::move(path), backend, nullptr, nullptr);
}

// Creates the one writable data file for stem in dir: "<stem>.data", or
// "<stem>.data.tmp" for vacuum's staging copy, holding id when given. Callers
// go through createDataFileForWrite or createUnregisteredDataFileForWrite.
//
// Panics if the name is already in use — either "<stem><suffix>" exists
// (rejected by O_EXCL, race-free against a concurrent creator) or a
// "<stem>.hint" was already written, which marks the stem as sealed. Both mean
// the stem generator returned a name this database already used. Neither is
// recoverable: the two guards are a pair, so they live in one function that a
// caller cannot half-apply.
[[nodiscard]] inline auto create_data_file_for_write(
    const std::filesystem::path &dir, const std::string &stem,
    std::string_view suffix, std::size_t capacity, IoBackend backend,
    std::shared_ptr<BufferPool> pool, std::shared_ptr<const FileId> id)
    -> std::shared_ptr<WritableDataFile> {
  const auto hint_path = dir / (stem + ".hint");
  // error_code overload: the question is "is this stem taken", and a stat
  // failure is not an answer to it — only an existing hint is.
  std::error_code hint_ec;
  if (std::filesystem::exists(hint_path, hint_ec)) {
    panic(std::format(
        "data file stem '{}' is already sealed: '{}' exists. Hint generation "
        "skips a file whose hint is already written, so every entry appended "
        "to it would be lost at recovery.",
        stem, hint_path.string()));
  }
  auto path = dir / (stem + std::string{suffix});
  if (backend == IoBackend::BufferPool) {
    const auto key = checked_id(id, "createDataFileForWrite").serial();
    return with_id<WritableDataFile>(
        WritableBufferPoolDataFile::create(
            std::move(path), capacity, /*exclusive=*/true,
            PoolIo{require_pool(std::move(pool), "createDataFileForWrite"),
                   key}),
        std::move(id));
  }
#ifndef __EMSCRIPTEN__
  if (backend == IoBackend::Mmap && capacity > 0) {
    return with_id<WritableDataFile>(
        WritableMmapDataFile::create(std::move(path), capacity,
                                     /*exclusive=*/true),
        std::move(id));
  }
#endif
  return with_id<WritableDataFile>(
      WritablePosixDataFile::create(std::move(path), capacity,
                                    /*exclusive=*/true),
      std::move(id));
}

// Creates an active file the engine registers under id: required on every
// back-end, as for openDataFileForRead.
export [[nodiscard]] inline auto createDataFileForWrite(
    const std::filesystem::path &dir, const std::string &stem,
    std::string_view suffix, std::size_t capacity, IoBackend backend,
    std::shared_ptr<BufferPool> pool, std::shared_ptr<const FileId> id)
    -> std::shared_ptr<WritableDataFile> {
  (void)checked_id(id, "createDataFileForWrite");
  return create_data_file_for_write(dir, stem, suffix, capacity, backend,
                                    std::move(pool), std::move(id));
}

// Creates a file the engine has not registered: vacuum's staging copy, which
// gets an id only once it is reopened under its final name, or a test's
// file. Not through the buffer pool (see stagingBackend).
export [[nodiscard]] inline auto createUnregisteredDataFileForWrite(
    const std::filesystem::path &dir, const std::string &stem,
    std::string_view suffix, std::size_t capacity, IoBackend backend)
    -> std::shared_ptr<WritableDataFile> {
  if (backend == IoBackend::BufferPool)
    throw std::logic_error{
        "createUnregisteredDataFileForWrite: the buffer pool needs a file id"};
  return create_data_file_for_write(dir, stem, suffix, capacity, backend,
                                    nullptr, nullptr);
}

// Moves a staged data file onto its final name, refusing to replace an
// existing target. std::filesystem::rename replaces silently, and the target
// is minted by the same stem generator as every other data file — so the
// replacement it would perform is a stem reuse destroying a live file.
//
// Checking the target first and then renaming is not equivalent: vacuum stages
// its copy while writers keep rotating, so a stem can appear in that window.
// The refusal has to be part of the placement itself.
//
// Panics on a name already in use, for the same reason createDataFileForWrite
// does; any other failure is an ordinary I/O error and throws. A throw means
// nothing was placed, on the fallback path as on renameat2's, as far as a
// removal under the same fault allows (#258).
export void renameDataFileExclusive(const std::filesystem::path &from,
                                    const std::filesystem::path &to) {
#if defined(__linux__) && defined(RENAME_NOREPLACE)
  if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(),
                  RENAME_NOREPLACE) == 0) {
    return;
  }
  if (errno == EEXIST) panic_on_reused_path(to);
  // Filesystems that do not implement the flag report EINVAL or ENOSYS; those
  // fall through to the portable path below. Anything else is a real error.
  if (errno != EINVAL && errno != ENOSYS) {
    throw std::system_error{
        errno, std::generic_category(),
        std::format("renameDataFileExclusive: cannot rename '{}' to '{}'",
                    from.string(), to.string())};
  }
#endif
  // link() fails with EEXIST instead of replacing, so the target is claimed
  // atomically. A crash between link and unlink leaves the staged file behind;
  // recovery removes stale .tmp files at open.
  if (::link(from.c_str(), to.c_str()) != 0) {
    if (errno == EEXIST) panic_on_reused_path(to);
    throw std::system_error{
        errno, std::generic_category(),
        std::format("renameDataFileExclusive: cannot link '{}' to '{}'",
                    from.string(), to.string())};
  }
  if (::unlink(from.c_str()) != 0) {
    const auto err = errno;
    // The link placed the file and the call is about to report it was not.
    // Take the target back so the caller's view holds: vacuum's cleanup
    // removes the staged name and would leave the placed one, a full copy
    // per retry. `to` is ours to remove, as link() just created it. Under a
    // fault that fails this too, both names stay for recovery, which deletes
    // a .data.tmp and a placed copy beside its source at open.
    (void)::unlink(to.c_str());
    throw std::system_error{
        err, std::generic_category(),
        std::format("renameDataFileExclusive: cannot unlink '{}'",
                    from.string())};
  }
}

// Makes dir's entries durable: the names created, renamed or removed in it so
// far. fdatasync on a file covers its bytes, not the entry that names it, so a
// new or renamed file can vanish at a power loss without this (#199). Called
// before anything depends on the entry — a durable ack into a new file, or the
// unlink of the file a rename replaces.
//
// A filesystem that cannot sync a directory reports EINVAL; that is taken as
// done, as PostgreSQL does. In the WASM build there is nothing to sync.
// checkpoint names the call site for fault injection, so a test that fails a
// site's sync fails only if that site still calls it.
export void sync_directory(const std::filesystem::path &dir,
                           [[maybe_unused]] const char *checkpoint) {
#ifdef BYTECASK_TESTING
  ::bytecask::testing::io_checkpoint(checkpoint);
#endif
#ifndef __EMSCRIPTEN__
  const auto fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd == -1) {
    throw std::system_error{
        errno, std::generic_category(),
        std::format("sync_directory: cannot open '{}'", dir.string())};
  }
  const auto rc = ::fsync(fd);
  const auto err = errno;
  ::close(fd);
  if (rc != 0 && err != EINVAL) {
    throw std::system_error{
        err, std::generic_category(),
        std::format("sync_directory: fsync of '{}' failed", dir.string())};
  }
#endif
}

// The paths of the entries in `dir`, `.` and `..` left out, in the order
// the filesystem lists them. std::filesystem::directory_iterator allocates
// each entry's path inside a noexcept function of libstdc++
// (_Dir::advance), so an allocation that fails there ends the process, and
// under GCC 15's runtime with a segmentation fault inside std::terminate
// (#598). Here a failed allocation throws std::bad_alloc, and an error from
// opendir or readdir std::system_error.
export auto list_directory(const std::filesystem::path &dir)
    -> std::vector<std::filesystem::path> {
  auto *d = ::opendir(dir.c_str());
  if (d == nullptr) {
    throw std::system_error{
        errno, std::generic_category(),
        std::format("list_directory: cannot open '{}'", dir.string())};
  }
  struct Closer {
    DIR *d;
    ~Closer() { ::closedir(d); }
  } closer{d};
  std::vector<std::filesystem::path> paths;
  for (;;) {
    errno = 0;
    const auto *entry = ::readdir(d);
    if (entry == nullptr) {
      if (errno != 0) {
        throw std::system_error{
            errno, std::generic_category(),
            std::format("list_directory: cannot read '{}'", dir.string())};
      }
      return paths;
    }
    const std::string_view name{entry->d_name};
    if (name != "." && name != "..")
      paths.push_back(dir / name);
  }
}

namespace {

// A buffered, writable descriptor for one of the helpers below: never
// O_DIRECT, so reads return what the page cache serves.
class RewriteFd {
public:
  explicit RewriteFd(std::filesystem::path path)
      : fd_{::open(path.c_str(), O_RDWR | O_CLOEXEC)}, path_{std::move(path)} {
    if (fd_ == -1) {
      throw std::system_error{
          errno, std::generic_category(),
          std::format("bytecask: cannot open '{}' to sync it", path_.string())};
    }
  }
  ~RewriteFd() { ::close(fd_); }
  RewriteFd(const RewriteFd &) = delete;
  RewriteFd &operator=(const RewriteFd &) = delete;
  RewriteFd(RewriteFd &&) = delete;
  RewriteFd &operator=(RewriteFd &&) = delete;

  [[nodiscard]] auto fd() const noexcept -> int { return fd_; }

  void sync() const {
#ifdef BYTECASK_TESTING
    FAULT_INJECTION_SYNC(io_rewrite_sync, fd_);
#endif
    if (portable_fdatasync(fd_) != 0) {
      throw std::system_error{
          errno, std::generic_category(),
          std::format("bytecask: fdatasync of '{}' failed", path_.string())};
    }
#ifdef BYTECASK_TESTING
    FAULT_CACHE_SYNCED(fd_);
#endif
  }

private:
  int fd_;
  std::filesystem::path path_;
};

} // namespace

// Makes the bytes a read of path returns now durable, whatever became of
// earlier syncs of it. After a failed fdatasync Linux marks the pages it
// covered clean without writing them (fsyncgate, #231): reads keep returning
// the bytes until the pages are evicted, and a later fdatasync, finding
// nothing dirty, returns 0 without writing them. A process killed before
// its sync leaves dirty pages the next one reads the same way. So the file
// is read back and every chunk written to the offset it came from — write()
// dirties a page even when its bytes do not change — and then synced: what
// was read is what the device holds, and a scan after this sees only that.
// Covers [0, end), at most max_file_bytes: nothing records which bytes an
// earlier process or a failed flush left undurable. Throws std::system_error
// on any I/O failure, leaving the file's contents as they were.
export void rewrite_durably(const std::filesystem::path &path, Offset end) {
  const RewriteFd f{path};
  const auto size = std::min<std::uintmax_t>(end, std::filesystem::file_size(path));
  static constexpr std::size_t kChunk = 1024 * 1024;
  const auto what = std::format("bytecask: rewrite of '{}'", path.string());
  std::vector<std::byte> buf(
      static_cast<std::size_t>(std::min<std::uintmax_t>(kChunk, size)));
  for (std::uintmax_t off = 0; off < size;) {
    const auto n =
        static_cast<std::size_t>(std::min<std::uintmax_t>(kChunk, size - off));
    pread_exact(f.fd(), off, std::span{buf}.first(n));
#ifdef BYTECASK_TESTING
    FAULT_CACHE_WRITE(f.fd(), off, n);
#endif
    check_write(::pwrite(f.fd(), buf.data(), n, narrow<off_t>(off)), n, what);
    off += n;
  }
  f.sync();
}

// Cuts path to size and syncs the new length, which fdatasync is required
// to persist.
export void truncate_durably(const std::filesystem::path &path, Offset size) {
  const RewriteFd f{path};
#ifdef BYTECASK_TESTING
  FAULT_INJECTION(io_truncate);
#endif
  if (::ftruncate(f.fd(), narrow<off_t>(size)) != 0) {
    throw std::system_error{
        errno, std::generic_category(),
        std::format("bytecask: truncate of '{}' failed", path.string())};
  }
  f.sync();
}

// What a sweep does at an entry that fails its CRC. Throw is the default:
// the entry is damage. Stop treats it as the end of the entries, for the one
// caller that has to find where a crash left the newest file and decides
// itself whether that is a tail (recovery_prepare_files).
export enum class OnDamage { Throw, Stop };

// Forward-only iterator over raw entries in a DataFile.
// Reads the file kChunkBytes at a time through DataFile::read_raw and frames
// entries out of that buffer, so a sweep costs about size() / kChunkBytes
// reads instead of one or two per entry (#146). An entry larger than a chunk
// grows the buffer to fit it; max_value_bytes bounds that growth.
// chunk_bytes is kChunkBytes outside the fuzz harness, which passes a few
// bytes so that its small inputs cross chunk boundaries.
// The yielded entry reuses its key and value storage: a reference to *it is
// valid until the next increment.
// Exceptions (CRC errors unless OnDamage::Stop, I/O failures) propagate to
// the caller.
export class DataFileIterator {
public:
  using iterator_concept = std::input_iterator_tag;
  using value_type = std::pair<DataEntry, Offset>;
  using difference_type = std::ptrdiff_t;

  static constexpr std::size_t kChunkBytes = 1024 * 1024;

  DataFileIterator() = default;

  explicit DataFileIterator(const DataFile& file, Offset start = 0,
                            OnDamage on_damage = OnDamage::Throw,
                            std::size_t chunk_bytes = kChunkBytes)
      : file_{&file}, next_offset_{start}, on_damage_{on_damage},
        chunk_bytes_{chunk_bytes} {
    advance();
  }

  auto operator*() const -> const value_type& { return current_; }

  auto operator++() -> DataFileIterator& {
    advance();
    return *this;
  }

  void operator++(int) { ++*this; }

  auto operator==(std::default_sentinel_t) const noexcept -> bool {
    return done_;
  }

  [[nodiscard]] auto next_offset() const noexcept -> Offset {
    return next_offset_;
  }

  [[nodiscard]] auto on_damage() const noexcept -> OnDamage {
    return on_damage_;
  }

private:
  // The sweep ends at a short header, a zeroed header (sequence 0: the
  // preallocated tail of an active file) or an entry running past size().
  // An entry that fails its CRC throws, or under OnDamage::Stop ends the
  // sweep there too.
  void advance() {
    done_ = true;
    const auto offset = next_offset_;
    const auto end = file_->size();
    if (offset + kHeaderSize > end) return;
    const auto hdr = bytecask::read_header(buffered(offset, kHeaderSize));
    if (hdr.sequence == 0) return;
    // An unknown type byte is damage, as a failed CRC is.
    if (!is_known_entry_type(hdr.entry_type)) {
      if (on_damage_ == OnDamage::Stop) return;
      throw std::runtime_error{std::format(
          "bytecask: unknown entry type {} at offset {} of '{}'",
          static_cast<unsigned>(hdr.entry_type), offset,
          file_->path().string())};
    }
    // A change marker is keyless with an 8-byte id; no promotion writes any
    // other shape, so one is damage too, before any consumer decodes it.
    if (hdr.entry_type == EntryType::ChangeMarker &&
        (hdr.key_size != 0 || hdr.value_size != kChangeMarkerIdBytes)) {
      if (on_damage_ == OnDamage::Stop) return;
      throw std::runtime_error{std::format(
          "bytecask: malformed change marker at offset {} of '{}'", offset,
          file_->path().string())};
    }
    const auto total = record_bytes(hdr);
    if (offset + total > end) return;
    const auto raw = buffered(offset, total);
    if (on_damage_ == OnDamage::Stop && !crc_matches(raw)) return;
    const auto view =
        record_view(raw, hdr, /*verify=*/on_damage_ == OnDamage::Throw);
    auto& [entry, entry_off] = current_;
    entry.sequence = view.sequence;
    entry.entry_type = view.entry_type;
    entry.key.assign(view.key.begin(), view.key.end());
    entry.value.assign(view.value.begin(), view.value.end());
    entry_off = offset;
    next_offset_ = offset + total;
    done_ = false;
  }

  // The len bytes at offset, read into buf_ first unless already there.
  // The caller has checked they lie below size(), so fewer means the file
  // shrank under the sweep. The sweep only moves forward, so offset is never
  // below buf_start_ and only the end of the buffer needs checking.
  auto buffered(Offset offset, std::size_t len) -> std::span<const std::byte> {
    assert(offset >= buf_start_);
    if (offset + len > buf_start_ + buf_len_) {
      const auto want = std::max(len, chunk_bytes_);
      if (buf_.size() < want) buf_.resize(want);
      buf_start_ = offset;
      buf_len_ = file_->read_raw(offset, buf_);
      if (buf_len_ < len)
        throw std::runtime_error{std::format(
            "bytecask: short read at offset {} of '{}'", offset,
            file_->path().string())};
    }
    return std::span<const std::byte>{buf_}.subspan(
        static_cast<std::size_t>(offset - buf_start_), len);
  }

  const DataFile* file_{};
  Offset next_offset_{};
  OnDamage on_damage_{OnDamage::Throw};
  std::size_t chunk_bytes_{kChunkBytes};
  value_type current_{};
  bool done_{true};
  std::vector<std::byte> buf_;
  Offset buf_start_{};
  std::size_t buf_len_{};
};

} // namespace bytecask

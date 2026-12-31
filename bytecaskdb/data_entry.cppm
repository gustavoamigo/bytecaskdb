// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — on-disk data entry layout and CRC validation

module;
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

export module bytecask.data_entry;

import bytecask.types;
import bytecask.serialization;

namespace bytecask {

// Entry layout (all fields little-endian, total = 15 + key_size + value_size +
// 4):
//
//   Offset  0: sequence   (u64) — monotonic sequence number
//   Offset  8: entry_type (u8)  — entry kind; 0 is always corrupt/uninitialized
//   Offset  9: key_size   (u16) — key length in bytes (0 for BulkBegin/BulkEnd)
//   Offset 11: value_size (u32) — value length in bytes (0 for Delete/Bulk*)
//   Offset 15: key data   (key_size bytes)
//   Offset 15+key_size: value data (value_size bytes)
//   Trailing: crc32 (u32) — CRC-32C (Castagnoli) over all preceding bytes

// Note: This struct is purely semantic for representing header fields in code.
// It contains implicit padding bytes and must not be used directly for raw
// buffer copying or mapped via memory casts (reinterpret_cast/memcpy).
export struct EntryHeader {
  std::uint64_t sequence{};
  EntryType entry_type{};
  std::uint16_t key_size{};
  std::uint32_t value_size{};
};

export constexpr std::size_t kHeaderSize = 15; // fixed leading fields
// Where entry_type sits: right after the u64 sequence, which a write that
// lands only a prefix of a header can leave incomplete.
export constexpr std::size_t kEntryTypeOffset = 8;
export constexpr std::size_t kCrcSize = 4;     // trailing CRC

// V02 data file header layout constants (kDataFileMagic,
// kDataFileFormatVersion, kDataFileHeaderSize) are defined in bytecask.types.
export struct DataFileHeader {
  std::uint32_t version{kDataFileFormatVersion};
  std::uint64_t vacuum_floor{0};
};

// Thrown when a data file's format version (filename suffix or valid-CRC
// header version) is not supported by this engine. Never skipped by lenient
// recovery (`fail_recovery_on_crc_errors = false`).
export class UnsupportedFormatError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
  ~UnsupportedFormatError() noexcept override;
};

UnsupportedFormatError::~UnsupportedFormatError() noexcept = default;

export struct DataEntry {
  std::uint64_t sequence;
  EntryType entry_type;
  std::vector<std::byte> key;
  std::vector<std::byte> value;
};

// Reads the fixed header fields from the first kHeaderSize bytes of buf.
export auto read_header(std::span<const std::byte> buf) -> EntryHeader {
  ByteReader r{buf};
  return EntryHeader{
      .sequence = r.get<std::uint64_t>(),
      .entry_type = static_cast<EntryType>(r.get<std::uint8_t>()),
      .key_size = r.get<std::uint16_t>(),
      .value_size = r.get<std::uint32_t>(),
  };
}

// Fills hdr_crc (19 bytes) with the 15-byte LE header at [0..14] and the
// 4-byte CRC at [15..18]. CRC covers header + key + value.
// All format knowledge (field layout, byte order, CRC scope) lives here.
export void write_header_and_crc(
    std::span<std::byte, kHeaderSize + kCrcSize> hdr_crc,
    std::uint64_t sequence, EntryType entry_type,
    std::span<const std::byte> key,
    std::span<const std::byte> value) {
  Crc32 crc{};
  ByteWriter w{hdr_crc, &crc};
  w.put(sequence);
  w.put(static_cast<std::uint8_t>(entry_type));
  w.put(narrow<std::uint16_t>(key.size()));
  w.put(narrow<std::uint32_t>(value.size()));

  // Key and value are not in hdr_crc but are covered by the CRC.
  crc.update(key);
  crc.update(value);

  // Append CRC after the header (not CRC-covered).
  w.put(crc.finalize());
}

// A value above this is not copied into a write buffer: it is written from
// the caller's bytes, through an iovec of its own.
export inline constexpr std::size_t kInlineValueBytes = 4096;

// The bytes an entry takes on disk.
export constexpr auto record_bytes(const DataEntryView &e) noexcept
    -> std::size_t {
  return kHeaderSize + e.key.size() + e.value.size() + kCrcSize;
}

// The bytes of an entry a write buffer holds: all of record_bytes but a value
// above kInlineValueBytes. Equal to record_bytes exactly when the value is
// copied too.
export constexpr auto inline_bytes(const DataEntryView &e) noexcept
    -> std::size_t {
  return e.value.size() <= kInlineValueBytes ? record_bytes(e)
                                             : record_bytes(e) - e.value.size();
}

// Serialize a single entry into a contiguous byte buffer.
// Used by tests and any path that needs a complete in-memory entry.
export auto serialize_entry(std::uint64_t sequence, EntryType entry_type,
                            std::span<const std::byte> key,
                            std::span<const std::byte> value)
    -> std::vector<std::byte> {
  std::array<std::byte, kHeaderSize + kCrcSize> hdr_crc{};
  write_header_and_crc(hdr_crc, sequence, entry_type, key, value);

  const auto total = kHeaderSize + key.size() + value.size() + kCrcSize;
  std::vector<std::byte> buf(total);
  ByteWriter w{buf};
  w.put_bytes({hdr_crc.data(), kHeaderSize});
  w.put_bytes(key);
  w.put_bytes(value);
  w.put_bytes({hdr_crc.data() + kHeaderSize, kCrcSize});
  return buf;
}

// Whether record — one whole entry, header through CRC — carries the CRC of
// its own bytes.
export auto crc_matches(std::span<const std::byte> record) -> bool {
  if (record.size() < kCrcSize) return false;
  Crc32 crc{};
  crc.update(record.subspan(0, record.size() - kCrcSize));
  return crc.finalize() ==
         read_le<std::uint32_t>(record, record.size() - kCrcSize);
}

// Validates buffer size and CRC integrity. Returns the parsed header.
// Throws std::runtime_error on size mismatch or CRC failure.
export auto parse_header_and_verify(std::span<const std::byte> buf) -> EntryHeader {
  if (buf.size() < kHeaderSize + kCrcSize) {
    throw std::runtime_error{"parse_header_and_verify: buffer too small"};
  }

  const auto header = read_header(buf);

  // A type byte outside the known set is damage, like a bad CRC: refused
  // here rather than left to fall through an exhaustive switch downstream.
  // The file sweep refuses it first, so a read by location never meets one.
  if (!is_known_entry_type(header.entry_type)) {
    throw std::runtime_error{"parse_header_and_verify: unknown entry type"};
  }
  if (header.entry_type == EntryType::ChangeMarker &&
      (header.key_size != 0 || header.value_size != kChangeMarkerIdBytes)) {
    throw std::runtime_error{
        "parse_header_and_verify: malformed change marker"};
  }

  if (buf.size() !=
      kHeaderSize + header.key_size + header.value_size + kCrcSize) {
    throw std::runtime_error{"parse_header_and_verify: buffer size mismatch"};
  }

  if (!crc_matches(buf)) {
    throw std::runtime_error{"parse_header_and_verify: CRC mismatch"};
  }

  return header;
}

// Deserializes a complete entry from buf (CRC-verified).
export auto deserialize_entry(std::span<const std::byte> buf) -> DataEntry {
  const auto h = parse_header_and_verify(buf);
  ByteReader r{buf.subspan(kHeaderSize)};
  auto key_span = r.get_bytes(h.key_size);
  auto val_span = r.get_bytes(h.value_size);
  return DataEntry{
      .sequence = h.sequence,
      .entry_type = h.entry_type,
      .key = {key_span.begin(), key_span.end()},
      .value = {val_span.begin(), val_span.end()},
  };
}

// Writes the fixed 20-byte V02 data file header into buf.
export void write_data_file_header(
    std::span<std::byte, kDataFileHeaderSize> buf,
    std::uint64_t vacuum_floor = 0) {
  Crc32 crc{};
  ByteWriter w{buf, &crc};
  w.put_bytes(kDataFileMagic);
  w.put(kDataFileFormatVersion);
  w.put(vacuum_floor);
  w.put(crc.finalize());
}

// Parses and validates a V02 data file header. Returns nullopt on truncation,
// wrong magic, wrong version, or CRC mismatch.
export [[nodiscard]] auto try_parse_data_file_header(
    std::span<const std::byte> buf) -> std::optional<DataFileHeader> {
  if (buf.size() < kDataFileHeaderSize) return std::nullopt;
  for (std::size_t i = 0; i < kDataFileMagic.size(); ++i) {
    if (buf[i] != kDataFileMagic[i]) return std::nullopt;
  }
  if (!crc_matches(buf.first(kDataFileHeaderSize))) return std::nullopt;
  ByteReader r{buf.subspan(
      kDataFileMagic.size(),
      kDataFileHeaderSize - kDataFileMagic.size() - kCrcSize)};
  const auto version = r.get<std::uint32_t>();
  if (version != kDataFileFormatVersion) return std::nullopt;
  const auto vacuum_floor = r.get<std::uint64_t>();
  return DataFileHeader{.version = version, .vacuum_floor = vacuum_floor};
}

// Parses and validates a V02 data file header, throwing std::runtime_error on
// any violation (truncation, bad magic, unsupported version, or CRC mismatch).
export [[nodiscard]] auto parse_data_file_header(
    std::span<const std::byte> buf, std::string_view context = {})
    -> DataFileHeader {
  const auto where =
      context.empty() ? std::string{} : std::format(" '{}'", context);
  if (buf.size() < kDataFileHeaderSize) {
    throw std::runtime_error{std::format(
        "bytecask: corrupt data file header{}: truncated ({} < {} bytes)",
        where, buf.size(), kDataFileHeaderSize)};
  }
  for (std::size_t i = 0; i < kDataFileMagic.size(); ++i) {
    if (buf[i] != kDataFileMagic[i]) {
      throw std::runtime_error{std::format(
          "bytecask: corrupt data file header{}: invalid magic", where)};
    }
  }
  if (!crc_matches(buf.first(kDataFileHeaderSize))) {
    throw std::runtime_error{std::format(
        "bytecask: corrupt data file header{}: CRC mismatch", where)};
  }
  ByteReader r{buf.subspan(
      kDataFileMagic.size(),
      kDataFileHeaderSize - kDataFileMagic.size() - kCrcSize)};
  const auto version = r.get<std::uint32_t>();
  if (version != kDataFileFormatVersion) {
    throw UnsupportedFormatError{std::format(
        "bytecask: unsupported data file version {}{} (expected {})", version,
        where, kDataFileFormatVersion)};
  }
  const auto vacuum_floor = r.get<std::uint64_t>();
  return DataFileHeader{.version = version, .vacuum_floor = vacuum_floor};
}

} // namespace bytecask

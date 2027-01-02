// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — engine benchmarks: throughput and latency vs RocksDB

// Benchmarks comparing ByteCaskDB against RocksDB across:
//  - Put throughput (ops/µs)
//  - Get throughput (ops/µs)
//  - Del throughput (ops/µs)
//  - Range scan (50 items from a key) throughput (scans/µs)
//  - Mixed real-life load: 80% get / 10% put / 10% del (ops/µs)
//  - Jitter: per-iteration latency histogrammed via custom counters (p50/p99)
//
// All benchmarks run in two modes:
//   - nosync: WriteOptions::sync = false  (OS page-cache durability)
//   - sync:   WriteOptions::sync = true   (fdatasync per write)
//
// Keys: each adapter provides generate_keys(); the default adapters use
//   UUIDv7-like prefix-heavy keys, the *_UUIDv4 variants random 16-byte binary UUIDv4.
// Values: random (incompressible) bytes, so a compressing engine cannot
//   shrink the dataset into its block cache.
//
// Each engine is opened in a fresh tmpdir per benchmark.
// After each benchmark the directory is removed.

#include <algorithm>
#include <atomic>
#include <benchmark/benchmark.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

// RocksDB
#ifndef BENCH_NO_ROCKSDB
#include <rocksdb/db.h>
#include <rocksdb/table.h>
#include <rocksdb/utilities/optimistic_transaction_db.h>
#include <rocksdb/utilities/transaction.h>
#include <rocksdb/write_batch.h>
#endif

// ByteCaskDB (C++20 modules)
import bytecask;
import bytecask.hint_entry;
import bytecask.hint_file;
import bytecask.types;

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

static constexpr std::size_t kValueSize = 245;
static constexpr int kRangeLen = 50;
static constexpr int kRangeLen1000 = 1000;

// Batch size: number of write operations grouped into a single atomic batch.
static constexpr int kBatchSize = 100;

// Reads a size from the environment, or returns fallback when it is unset.
static auto env_size(const char *name, std::size_t fallback) -> std::size_t {
  const char *env = std::getenv(name);
  return env && *env ? static_cast<std::size_t>(std::stoull(env)) : fallback;
}

static const std::size_t kDatasetSize = env_size("BC_DATASET_SIZE", 50'000);

static constexpr std::size_t kMaxSamples = 1'000'000;
static const int kCasStockItems = [] {
  const char *env = std::getenv("BC_CAS_STOCK_ITEMS");
  if (env && *env)
    return std::stoi(env);
  return 100;
}();

// ---------------------------------------------------------------------------
// Key / value helpers
// ---------------------------------------------------------------------------

namespace {

auto generate_prefixed_keys(std::size_t n) -> std::vector<std::string> {
  static constexpr std::array prefixes = {
      "user::", "order::", "session::", "invoice::", "product::"};
  std::vector<std::string> keys;
  keys.reserve(n);
  const auto per_prefix = n / prefixes.size();

  for (const auto *pfx : prefixes) {
    for (std::size_t i = 0; i < per_prefix; ++i) {
      std::ostringstream oss;
      oss << pfx << "018f6e2c-" << std::hex << std::setfill('0') << std::setw(4)
          << (i >> 16) << "-7000-8000-" << std::setw(12) << (i & 0xFFFFFFFFULL);
      keys.push_back(oss.str());
    }
  }
  return keys;
}

// Generates n binary-encoded UUIDv4 keys (16 bytes each, fully random).
// Fixed seed ensures the same dataset is used across populate and lookup paths.
auto generate_uuid_keys(std::size_t n) -> std::vector<std::string> {
  std::mt19937_64 rng{0xDEADBEEFCAFEBABEULL};
  std::uniform_int_distribution<std::uint64_t> dist;
  std::vector<std::string> keys;
  keys.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    std::string key(16, '\0');
    auto hi = dist(rng);
    auto lo = dist(rng);
    // UUIDv4: version = 4, variant = 1
    hi = (hi & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    lo = (lo & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
    std::memcpy(key.data(), &hi, 8);
    std::memcpy(key.data() + 8, &lo, 8);
    keys.push_back(std::move(key));
  }
  return keys;
}

auto make_value() -> std::vector<std::byte> {
  std::mt19937 rng{0x1234ABCD};
  std::uniform_int_distribution<unsigned int> dist{0, 255};
  std::vector<std::byte> v(kValueSize);
  for (auto &b : v)
    b = static_cast<std::byte>(dist(rng));
  return v;
}

auto bc_key(const std::string &s) -> bytecask::BytesView {
  return std::as_bytes(std::span{s.data(), s.size()});
}

// Formats a prefixed key into buf and returns a BytesView over the written bytes.
// Used only by ParRecoverySetup to generate keys without heap allocation.
auto make_key(char *buf, std::size_t buf_size,
              const char *prefix, std::size_t idx) -> bytecask::BytesView {
  auto len = static_cast<std::size_t>(
      std::snprintf(buf, buf_size, "%s018f6e2c-%04zx-7000-8000-%012zx",
                    prefix, idx >> 16, idx & std::size_t{0xFFFFFFFF}));
  return std::as_bytes(std::span{buf, len});
}

auto bc_val(const std::vector<std::byte> &v) -> bytecask::BytesView {
  return std::span<const std::byte>{v.data(), v.size()};
}

// Wraps the reinterpret_cast needed to view a byte vector as a C char array.
// RocksDB's Slice takes a const char*.
auto bytes_to_chars(const std::vector<std::byte> &v) -> const char * {
  return reinterpret_cast<const char *>(v.data());
}

#ifndef BENCH_NO_ROCKSDB
auto rdb_slice(const std::string &s) -> rocksdb::Slice {
  return {s.data(), s.size()};
}

auto rdb_val_slice(const std::vector<std::byte> &v) -> rocksdb::Slice {
  return {bytes_to_chars(v), v.size()};
}
#endif

// ---------------------------------------------------------------------------
// CAS benchmark helpers
// ---------------------------------------------------------------------------

auto generate_stock_keys() -> std::vector<std::string> {
  std::vector<std::string> keys;
  keys.reserve(kCasStockItems);
  for (int i = 0; i < kCasStockItems; ++i) {
    std::ostringstream oss;
    oss << "stock:" << std::setfill('0') << std::setw(3) << i;
    keys.push_back(oss.str());
  }
  return keys;
}

auto encode_u64(std::uint64_t v) -> std::vector<std::byte> {
  std::vector<std::byte> buf(sizeof(v));
  std::memcpy(buf.data(), &v, sizeof(v));
  return buf;
}

auto decode_u64_bytes(const bytecask::Bytes &buf) -> std::uint64_t {
  std::uint64_t v = 0;
  if (buf.size() >= sizeof(v))
    std::memcpy(&v, buf.data(), sizeof(v));
  return v;
}

auto decode_u64_str(const std::string &buf) -> std::uint64_t {
  std::uint64_t v = 0;
  if (buf.size() >= sizeof(v))
    std::memcpy(&v, buf.data(), sizeof(v));
  return v;
}

// ---------------------------------------------------------------------------
// Jitter helpers
// ---------------------------------------------------------------------------

auto percentile(std::vector<double> &samples, double pct) -> double {
  if (samples.empty())
    return 0.0;
  std::sort(samples.begin(), samples.end());
  const auto idx = static_cast<std::size_t>(
      pct / 100.0 * static_cast<double>(samples.size() - 1));
  return samples[idx];
}

void attach_jitter(benchmark::State &state, std::vector<double> &samples) {
  state.counters["lat_p50_ns"] = benchmark::Counter(
      percentile(samples, 50.0), benchmark::Counter::kDefaults);
  state.counters["lat_p99_ns"] = benchmark::Counter(
      percentile(samples, 99.0), benchmark::Counter::kDefaults);
}

// ---------------------------------------------------------------------------
// Temporary directory RAII
// ---------------------------------------------------------------------------F

struct TmpDir {
  std::filesystem::path path;

  explicit TmpDir(std::string_view name) {
    const char *base = std::getenv("BC_BENCH_DIR");
    auto parent = base && *base ? std::filesystem::path{base}
                                : std::filesystem::temp_directory_path();
    path = parent / ("engine_bench_" + std::string{name} + "_" +
                     std::to_string(reinterpret_cast<std::uintptr_t>(this)));
    std::filesystem::create_directories(path);
  }

  ~TmpDir() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }

  TmpDir(const TmpDir &) = delete;
  TmpDir &operator=(const TmpDir &) = delete;
  TmpDir(TmpDir &&o) noexcept : path{std::move(o.path)} { o.path.clear(); }
  TmpDir &operator=(TmpDir &&) = delete;
};

// ===========================================================================
// Engine adapters — normalize each engine's API for generic benchmarks.
// ===========================================================================

// What a real optimistic client does after losing a commit: sleep a little
// before trying again, doubling with jitter, so contending writers spread
// out instead of re-colliding in lockstep. A tight retry loop measures the
// engine's conflict detection, not a workload. The first retry is immediate
// — one lost race is not contention — and the delay is capped well below a
// commit's own latency. Applied to every engine's CAS adapter alike.
inline void cas_backoff(std::uint64_t failed_attempts) {
  if (failed_attempts < 2) return;
  thread_local std::mt19937 rng{std::random_device{}()};
  const auto exponent = std::min<std::uint64_t>(failed_attempts - 2, 5);
  const auto max_us = std::uint64_t{50} << exponent;  // 50 µs .. 1.6 ms
  std::uniform_int_distribution<std::uint64_t> dist{0, max_us};
  std::this_thread::sleep_for(std::chrono::microseconds{dist(rng)});
}

// Total buffer pool footprint for the BufferPool adapter — the default, so
// every fixture allocates one and it is sized to the dataset rather than
// fixed: ~512 B per key against ~300 B per entry on disk keeps the whole
// dataset resident once warmed, so the rows measure the hit path (the
// pool_hit_ratio counter on the read rows confirms it), and the 256 MiB
// floor clears DB::open's 2 x max_file_bytes minimum with room to spare.
// BC_POOL_BYTES overrides it, to measure a pool smaller than the dataset.
static const std::size_t kPoolCapacityBytes = env_size(
    "BC_POOL_BYTES", std::max(std::size_t{256} << 20, kDatasetSize * 512));

// Data file rotation threshold for the ByteCaskDB adapters. BC_MAX_FILE_BYTES
// overrides the engine default; a small pool needs it, since DB::open requires
// the pool to hold at least two files.
static const std::size_t kMaxFileBytes =
    env_size("BC_MAX_FILE_BYTES", bytecask::Options{}.max_file_bytes);

template <bytecask::IoBackend Backend>
struct BcAdapterBase {
  static auto generate_keys(std::size_t n) { return generate_prefixed_keys(n); }

  static auto open_options() -> bytecask::Options {
    bytecask::Options opts;
    opts.max_file_bytes = kMaxFileBytes;
    opts.io_backend = Backend;
    if constexpr (Backend == bytecask::IoBackend::BufferPool) {
      opts.buffer_pool = {.capacity_bytes = kPoolCapacityBytes,
                          .direct_io = true};
    }
    return opts;
  }

  struct Db {
    TmpDir dir;
    bytecask::DB engine;

    Db(std::string_view tag, const std::vector<std::string> *populate_keys,
       const std::vector<std::byte> *populate_val)
        : dir{tag}, engine{bytecask::DB::open(dir.path, open_options())} {
      if (populate_keys) {
        static constexpr std::size_t kPopulateBatchSize = 100;
        bytecask::WriteOptions wo;
        wo.sync = false;
        const auto n = populate_keys->size();
        for (std::size_t i = 0; i < n; i += kPopulateBatchSize) {
          auto end = std::min(i + kPopulateBatchSize, n);
          bytecask::WritePlan plan;
          for (std::size_t j = i; j < end; ++j) {
            plan.put(bc_key((*populate_keys)[j]), bc_val(*populate_val));
          }
          wo.sync = (end == n);
          (void)engine.apply_batch(wo, std::move(plan));
        }
        // One read of every key so the sealed files are resident before the
        // timed loop: the page cache already holds them after populate, but a
        // pool fills only on a read miss, and a cold pool would spend the
        // first pass on O_DIRECT fills rather than hits.
        bytecask::ReadOptions ro;
        ro.verify_checksums = false;
        bytecask::Bytes value;
        for (const auto &k : *populate_keys) {
          (void)engine.get(ro, bc_key(k), value);
        }
      }
    }
  };

  // Pool hits and misses so far, for a delta across the timed loop.
  static auto pool_counts(Db &db) -> std::pair<double, double> {
    const auto stats = db.engine.stats();
    return {static_cast<double>(stats.at("bytecask.pool_hits")),
            static_cast<double>(stats.at("bytecask.pool_misses"))};
  }

  static auto open_empty(std::string_view tag) -> Db {
    return Db{tag, nullptr, nullptr};
  }

  static auto open_populated(std::string_view tag,
                             const std::vector<std::string> &keys,
                             const std::vector<std::byte> &val) -> Db {
    return Db{tag, &keys, &val};
  }

  static void put(Db &db, const std::string &k, const std::vector<std::byte> &v,
                  bool sync) {
    bytecask::WriteOptions wo;
    wo.sync = sync;
    db.engine.put(wo, bc_key(k), bc_val(v));
  }

  static void get(Db &db, const std::string &k) {
    bytecask::ReadOptions ro;
    ro.verify_checksums = false;
    bytecask::Bytes value;
    auto found = db.engine.get(ro, bc_key(k), value);
    benchmark::DoNotOptimize(found);
    benchmark::DoNotOptimize(value.data());
  }

  static void del(Db &db, const std::string &k, bool sync) {
    bytecask::WriteOptions wo;
    wo.sync = sync;
    std::ignore = db.engine.del(wo, bc_key(k));
  }

  static void range(Db &db, const std::string &k, int limit) {
    bytecask::ReadOptions ro;
    ro.verify_checksums = false;
    auto range = db.engine.iter_from(ro, bc_key(k));
    int count = 0;
    for (auto it = range.begin(); it != range.end() && count < limit;
         ++it, ++count) {
      auto &entry = *it;
      benchmark::DoNotOptimize(entry.key.data());
      benchmark::DoNotOptimize(entry.value.data());
    }
  }

  // Batch: 90% put + 10% del in a single atomic apply_batch call.
  static void apply_batch(Db &db, const std::vector<std::string> &keys,
                          const std::vector<std::byte> &val, std::size_t start,
                          int count, bool sync) {
    bytecask::WritePlan plan;
    for (int i = 0; i < count; ++i) {
      const auto &k = keys[(start + i) % keys.size()];
      if (i % 10 == 9) {
        plan.del(bc_key(k));
      } else {
        plan.put(bc_key(k), bc_val(val));
      }
    }
    bytecask::WriteOptions wo;
    wo.sync = sync;
    (void)db.engine.apply_batch(wo, std::move(plan));
  }
};

// BcAdapter: default ByteCaskDB adapter behind the unlabeled "ByteCaskDB/..."
// benchmarks. Sealed files are served from the buffer pool, warmed to a
// ~100 % hit ratio. BcMmapAdapter and BcPreadAdapter are the mmap and pread
// counterparts, benchmarked separately as "ByteCaskDB_Mmap/..." and
// "ByteCaskDB_Pread/...".
using BcAdapter = BcAdapterBase<bytecask::IoBackend::BufferPool>;

// BcMmapAdapter: zero-copy mmap reads, the bar the pool's hit path is
// measured against.
using BcMmapAdapter = BcAdapterBase<bytecask::IoBackend::Mmap>;

// BcPreadAdapter: pread-based read path.
using BcPreadAdapter = BcAdapterBase<bytecask::IoBackend::Pread>;

// Attaches the pool hit ratio over the timed loop to rows of adapters that
// expose it, so a pool-backed row states whether it measured hits or fills.
template <typename A, typename Db>
struct PoolHitRatio {
  Db &db;
  double hits0{0};
  double misses0{0};

  explicit PoolHitRatio(Db &d) : db{d} {
    if constexpr (requires { A::pool_counts(db); }) {
      std::tie(hits0, misses0) = A::pool_counts(db);
    }
  }

  void attach(benchmark::State &state) const {
    if constexpr (requires { A::pool_counts(db); }) {
      const auto [hits, misses] = A::pool_counts(db);
      const auto total = (hits - hits0) + (misses - misses0);
      if (total > 0) {
        state.counters["pool_hit_ratio"] = benchmark::Counter(
            (hits - hits0) / total, benchmark::Counter::kAvgThreads);
      }
    }
  }
};

struct BcCasAdapter {
  struct Db {
    TmpDir dir;
    bytecask::DB engine;
    std::vector<std::string> stock_keys;

    explicit Db(std::string_view tag)
        : dir{tag}, engine{bytecask::DB::open(dir.path)},
          stock_keys{generate_stock_keys()} {
      auto background_keys = generate_prefixed_keys(kDatasetSize);
      auto background_val = make_value();
      constexpr std::size_t kPopulateBatchSize = 100;
      bytecask::WriteOptions wo;
      wo.sync = false;
      const auto n = background_keys.size();
      for (std::size_t i = 0; i < n; i += kPopulateBatchSize) {
        auto end = std::min(i + kPopulateBatchSize, n);
        bytecask::WritePlan plan;
        for (std::size_t j = i; j < end; ++j) {
          plan.put(bc_key(background_keys[j]), bc_val(background_val));
        }
        (void)engine.apply_batch(wo, std::move(plan));
      }
      bytecask::WritePlan stock_plan;
      auto zero = encode_u64(0);
      for (const auto &k : stock_keys) {
        stock_plan.put(bc_key(k), bc_val(zero));
      }
      wo.sync = true;
      (void)engine.apply_batch(wo, std::move(stock_plan));
    }
  };

  template <bool Sync>
  static auto cas_increment(Db &db, const std::string &key)
      -> std::uint64_t {
    std::uint64_t attempts = 0;
    bytecask::WriteOptions wo;
    wo.sync = Sync;
    for (;;) {
      ++attempts;
      auto snap = db.engine.snapshot();
      bytecask::Bytes out;
      (void)snap.get({.verify_checksums = false}, bc_key(key), out);
      auto new_val = encode_u64(decode_u64_bytes(out) + 1);

      bytecask::WritePlan plan{std::move(snap)};
      plan.ensure_unchanged(bc_key(key));
      plan.put(bc_key(key), bc_val(new_val));

      if (db.engine.apply_batch(wo, std::move(plan)))
        return attempts;
      cas_backoff(attempts);
    }
  }
};

#ifndef BENCH_NO_ROCKSDB
template <bool UseCache = true> struct RdbAdapter {
  static auto generate_keys(std::size_t n) { return generate_prefixed_keys(n); }

  struct Db {
    TmpDir dir;
    rocksdb::DB *raw{nullptr};

    Db(std::string_view tag, const std::vector<std::string> *populate_keys,
       const std::vector<std::byte> *populate_val)
        : dir{tag} {
      rocksdb::Options opts;
      opts.create_if_missing = true;
      if constexpr (!UseCache) {
        rocksdb::BlockBasedTableOptions table_opts;
        table_opts.no_block_cache = true;
        opts.table_factory.reset(
            rocksdb::NewBlockBasedTableFactory(table_opts));
      }
      auto s = rocksdb::DB::Open(opts, dir.path.string(), &raw);
      if (!s.ok())
        throw std::runtime_error{"RocksDB open failed: " + s.ToString()};

      if (populate_keys) {
        constexpr std::size_t kPopulateBatchSize = 100;
        rocksdb::WriteOptions wo;
        wo.sync = false;
        const auto n = populate_keys->size();
        for (std::size_t i = 0; i < n; i += kPopulateBatchSize) {
          auto end = std::min(i + kPopulateBatchSize, n);
          rocksdb::WriteBatch wb;
          for (std::size_t j = i; j < end; ++j) {
            wb.Put(rdb_slice((*populate_keys)[j]),
                   rdb_val_slice(*populate_val));
          }
          s = raw->Write(wo, &wb);
          if (!s.ok())
            throw std::runtime_error{"RocksDB put failed: " + s.ToString()};
        }
      }
    }

    ~Db() { delete raw; }
    Db(const Db &) = delete;
    Db &operator=(const Db &) = delete;
  };

  static auto open_empty(std::string_view tag) -> Db {
    return Db{tag, nullptr, nullptr};
  }

  static auto open_populated(std::string_view tag,
                             const std::vector<std::string> &keys,
                             const std::vector<std::byte> &val) -> Db {
    return Db{tag, &keys, &val};
  }

  static void put(Db &db, const std::string &k, const std::vector<std::byte> &v,
                  bool sync) {
    rocksdb::WriteOptions wo;
    wo.sync = sync;
    auto s = db.raw->Put(wo, rdb_slice(k), rdb_val_slice(v));
    benchmark::DoNotOptimize(s);
  }

  static void get(Db &db, const std::string &k) {
    rocksdb::ReadOptions ro;
    ro.verify_checksums = false;
    if constexpr (!UseCache)
      ro.fill_cache = false;
    std::string value;
    auto s = db.raw->Get(ro, rdb_slice(k), &value);
    benchmark::DoNotOptimize(value);
  }

  static void del(Db &db, const std::string &k, bool sync) {
    rocksdb::WriteOptions wo;
    wo.sync = sync;
    auto s = db.raw->Delete(wo, rdb_slice(k));
    benchmark::DoNotOptimize(s);
  }

  static void range(Db &db, const std::string &k, int limit) {
    rocksdb::ReadOptions ro;
    ro.verify_checksums = false;
    if constexpr (!UseCache)
      ro.fill_cache = false;
    std::unique_ptr<rocksdb::Iterator> it{db.raw->NewIterator(ro)};
    it->Seek(rdb_slice(k));
    int count = 0;
    for (; it->Valid() && count < limit; it->Next(), ++count) {
      benchmark::DoNotOptimize(it->value());
    }
  }

  // Batch: 90% put + 10% del in a single atomic WriteBatch call.
  static void apply_batch(Db &db, const std::vector<std::string> &keys,
                          const std::vector<std::byte> &val, std::size_t start,
                          int count, bool sync) {
    rocksdb::WriteBatch wb;
    for (int i = 0; i < count; ++i) {
      const auto &k = keys[(start + i) % keys.size()];
      if (i % 10 == 9) {
        std::ignore = wb.Delete(rdb_slice(k));
      } else {
        std::ignore = wb.Put(rdb_slice(k), rdb_val_slice(val));
      }
    }
    rocksdb::WriteOptions wo;
    wo.sync = sync;
    auto s = db.raw->Write(wo, &wb);
    benchmark::DoNotOptimize(s);
  }
};

struct RdbCasAdapter {
  struct Db {
    TmpDir dir;
    rocksdb::OptimisticTransactionDB *txn_db{nullptr};
    std::vector<std::string> stock_keys;

    explicit Db(std::string_view tag)
        : dir{tag}, stock_keys{generate_stock_keys()} {
      rocksdb::Options opts;
      opts.create_if_missing = true;
      auto s = rocksdb::OptimisticTransactionDB::Open(
          opts, dir.path.string(), &txn_db);
      if (!s.ok())
        throw std::runtime_error{
            "OptimisticTransactionDB open failed: " + s.ToString()};

      auto background_keys = generate_prefixed_keys(kDatasetSize);
      auto background_val = make_value();
      constexpr std::size_t kPopulateBatchSize = 100;
      rocksdb::WriteOptions wo;
      wo.sync = false;
      const auto n = background_keys.size();
      for (std::size_t i = 0; i < n; i += kPopulateBatchSize) {
        auto end = std::min(i + kPopulateBatchSize, n);
        rocksdb::WriteBatch wb;
        for (std::size_t j = i; j < end; ++j) {
          wb.Put(rdb_slice(background_keys[j]),
                 rdb_val_slice(background_val));
        }
        s = txn_db->Write(wo, &wb);
        if (!s.ok())
          throw std::runtime_error{"RocksDB populate failed: " + s.ToString()};
      }

      wo.sync = true;
      auto zero = encode_u64(0);
      rocksdb::WriteBatch stock_wb;
      for (const auto &k : stock_keys) {
        stock_wb.Put(rdb_slice(k), rdb_val_slice(zero));
      }
      s = txn_db->Write(wo, &stock_wb);
      if (!s.ok())
        throw std::runtime_error{
            "OptimisticTransactionDB stock populate failed: " + s.ToString()};
    }

    ~Db() { delete txn_db; }
    Db(const Db &) = delete;
    Db &operator=(const Db &) = delete;
  };

  template <bool Sync>
  static auto cas_increment(Db &db, const std::string &key)
      -> std::uint64_t {
    rocksdb::WriteOptions wo;
    wo.sync = Sync;
    std::uint64_t attempts = 0;

    for (;;) {
      ++attempts;
      auto *txn = db.txn_db->BeginTransaction(wo);
      txn->SetSnapshot();
      rocksdb::ReadOptions snap_ro;
      snap_ro.snapshot = txn->GetSnapshot();
      std::string value;
      auto s = txn->GetForUpdate(snap_ro, rdb_slice(key), &value);
      if (!s.ok() && !s.IsNotFound()) {
        delete txn;
        throw std::runtime_error{"GetForUpdate failed: " + s.ToString()};
      }
      auto new_val = encode_u64(decode_u64_str(value) + 1);
      txn->Put(rdb_slice(key),
               rocksdb::Slice(bytes_to_chars(new_val), new_val.size()));
      s = txn->Commit();
      delete txn;
      if (s.ok())
        return attempts;
      if (s.IsTryAgain() || s.IsBusy()) {
        cas_backoff(attempts);
        continue;
      }
      throw std::runtime_error{"CAS commit failed: " + s.ToString()};
    }
  }
};
#endif // BENCH_NO_ROCKSDB

// ===========================================================================
// Generic benchmark templates
// ===========================================================================

// ──────────────────────────── Put ────────────────────────────────────────────

template <typename A, bool Sync> void BM_Put(benchmark::State &state) {
  static auto keys = A::generate_keys(kDatasetSize);
  static auto val = make_value();
  static auto db = A::open_empty("put");

  std::size_t idx = 0;
  std::vector<double> samples;
  if constexpr (Sync)
    samples.reserve(std::min(kMaxSamples, std::size_t{10000}));
  else
    samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto &k = keys[idx % keys.size()];
    const auto t0 = std::chrono::high_resolution_clock::now();
    A::put(db, k, val, Sync);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ──────────────────────────── Get ────────────────────────────────────────────

template <typename A> void BM_Get(benchmark::State &state) {
  static auto keys = A::generate_keys(kDatasetSize);
  static auto val = make_value();
  static auto db = A::open_populated("get", keys, val);
  const PoolHitRatio<A, typename A::Db> pool_ratio{db};

  std::size_t idx = 0;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto &k = keys[idx % keys.size()];
    const auto t0 = std::chrono::high_resolution_clock::now();
    A::get(db, k);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
  pool_ratio.attach(state);
}

// ──────────────────────────── Del ────────────────────────────────────────────

template <typename A, bool Sync> void BM_Del(benchmark::State &state) {
  static auto keys = A::generate_keys(kDatasetSize);
  static auto val = make_value();
  static auto db = A::open_populated("del", keys, val);

  // idx must be static, not a local: db is static and its deleted/present
  // state carries across --benchmark_repetitions, so idx has to carry the
  // matching cursor or the two desync. A local idx resets to 0 every
  // repetition while db does not, so a later repetition can start by
  // re-deleting keys the previous repetition already removed — del on an
  // absent key is a documented no-op fast path (no write, no fsync), so
  // those iterations report near-zero cost instead of a real synced delete.
  // That produced exactly the bimodal, wildly-varying Del/Sync numbers this
  // fixes: median far below the mean, stddev larger than the mean.
  static std::size_t idx = 0;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto &k = keys[idx % keys.size()];
    // Re-insert if we've cycled through all keys so del always has something.
    // Paused: an unpaused refill dumps a full dataset's worth of Put calls
    // into whichever single iteration happens to trigger it, and Google
    // Benchmark's own real_time/cpu_time average that iteration's cost over
    // every iteration in the repetition — the fewer iterations that
    // repetition ran, the larger the resulting outlier.
    if (idx > 0 && idx % keys.size() == 0) {
      state.PauseTiming();
      for (const auto &rk : keys)
        A::put(db, rk, val, false);
      state.ResumeTiming();
    }
    const auto t0 = std::chrono::high_resolution_clock::now();
    A::del(db, k, Sync);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ──────────────────────────── CountRange ─────────────────────────────────────
//
// A range estimate as the MariaDB plugin's records_in_range makes it: the
// keys in [k_i, k_{i+Len}) of the sorted key set, counted no further than the
// plugin's 1,024 cap. Count uses Snapshot::count_keys; Walk steps keys_from to
// the end of the range, the walk count_keys replaced. Len 0 is an empty
// range between two adjacent keys.

template <typename A, int RangeLen, bool Walk>
void BM_CountRange(benchmark::State &state) {
  static auto keys = [] {
    auto k = A::generate_keys(kDatasetSize);
    std::ranges::sort(k);
    return k;
  }();
  static auto val = make_value();
  static auto db = A::open_populated("countrange", keys, val);
  const auto snap = db.engine.snapshot();
  constexpr std::size_t kCap = 1024;
  bytecask::ReadOptions ro;
  ro.verify_checksums = false;

  std::size_t idx = 0;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto i = idx % (keys.size() - RangeLen - 1);
    const auto from = RangeLen == 0 ? keys[i] + '\x01' : keys[i];
    const auto &to = keys[i + (RangeLen == 0 ? 1 : RangeLen)];
    const auto t0 = std::chrono::high_resolution_clock::now();
    std::size_t n = 0;
    if constexpr (Walk) {
      for (const auto &k : snap.keys_from(ro, bc_key(from))) {
        if (n >= kCap || !std::ranges::lexicographical_compare(k, bc_key(to)))
          break;
        ++n;
      }
    } else {
      n = snap.count_keys(bc_key(from), bc_key(to), kCap);
    }
    benchmark::DoNotOptimize(n);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ──────────────────────────── Plan bases ─────────────────────────────────────

// What a plan is checked against: the snapshot itself, or its sequence and
// marker, which is what a plan sent to another node carries.
enum class PlanBase { Snapshot, ReadPoint };

template <PlanBase Base>
auto plan_from(bytecask::Snapshot snap) -> bytecask::WritePlan {
  if constexpr (Base == PlanBase::ReadPoint)
    return bytecask::WritePlan{snap.sequence(), snap.marker()};
  else
    return bytecask::WritePlan{std::move(snap)};
}

// Visits the key set out of order, so that neighbouring writes do not share a
// leaf. A prime, so every key comes up before one repeats.
constexpr std::size_t kKeyStride = 7919;

// apply_batch of a plan that puts Count keys, after one unrelated write since
// its base. Insert puts keys absent from the database, which a read point can
// check only against the delete log; each iteration deletes them again,
// untimed, so the log holds recent deletes and the key count stays put. Only
// apply_batch is timed.
template <typename A, PlanBase Base, int Count, bool Insert>
void BM_PlanBase(benchmark::State &state) {
  static auto keys = A::generate_keys(kDatasetSize);
  static auto val = make_value();
  // Not static: these rows would hold eight databases open to the end.
  auto db = A::open_populated("planbase", keys, val);
  bytecask::WriteOptions wo;
  wo.sync = false;

  std::size_t idx = 0;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);
  std::vector<std::string> written(Count);

  for (auto _ : state) {
    for (auto &k : written) {
      k = keys[idx++ * kKeyStride % keys.size()];
      if constexpr (Insert) k += '\x01';
    }
    auto plan = plan_from<Base>(db.engine.snapshot());
    for (const auto &k : written) plan.put(bc_key(k), bc_val(val));
    db.engine.put(wo, bc_key("~unrelated"), bc_val(val));

    const auto t0 = std::chrono::high_resolution_clock::now();
    const auto result = db.engine.apply_batch(wo, std::move(plan));
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (!result) {
      state.SkipWithError("the plan was refused");
      break;
    }
    const auto ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    state.SetIterationTime(ns / 1e9);
    if (samples.size() < kMaxSamples) samples.push_back(ns);

    if constexpr (Insert) {
      bytecask::WritePlan undo;
      for (const auto &k : written) undo.del(bc_key(k));
      (void)db.engine.apply_batch(wo, std::move(undo));
    }
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * Count);
  state.counters["ops_per_us"] =
      benchmark::Counter(static_cast<double>(state.iterations()) * Count,
                         benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ──────────────────────────── RangeGuard ─────────────────────────────────────
//
// apply_batch of a plan that guards [k_i, k_{i+Len}) of the sorted key set
// and puts one key outside it, after another write since its snapshot. The
// write is to the key after the range (Conflict false: the plan commits) or
// to the range's last key (Conflict true: it is refused). Only apply_batch is
// timed.

template <typename A, int RangeLen, bool Conflict,
          PlanBase Base = PlanBase::Snapshot>
void BM_RangeGuard(benchmark::State &state) {
  static auto keys = [] {
    auto k = A::generate_keys(kDatasetSize);
    std::ranges::sort(k);
    return k;
  }();
  static auto val = make_value();
  static auto db = A::open_populated("rangeguard", keys, val);
  bytecask::WriteOptions wo;
  wo.sync = false;

  std::size_t idx = 0;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto i = idx * 7 % (keys.size() - RangeLen - 1);
    const auto &to = keys[i + RangeLen];
    auto plan = plan_from<Base>(db.engine.snapshot());
    plan.ensure_range_unchanged(bc_key(keys[i]), bc_key(to));
    plan.put(bc_key("~guarded"), bc_val(val));
    db.engine.put(wo, bc_key(Conflict ? keys[i + RangeLen - 1] : to),
                  bc_val(val));
    const auto t0 = std::chrono::high_resolution_clock::now();
    const auto result = db.engine.apply_batch(wo, std::move(plan));
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (result.has_value() == Conflict) {
      state.SkipWithError("the plan's outcome is not the case's");
      break;
    }
    const auto ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    state.SetIterationTime(ns / 1e9);
    if (samples.size() < kMaxSamples) samples.push_back(ns);
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ──────────────────────────── Replication ────────────────────────────────────
//
// A follower that keeps up with a leader, one slice per iteration: the leader
// commits Units units of UnitOps puts, changes_since reads them, and the
// follower ingests them, with one fdatasync. Each row times one stage: Read is
// a snapshot and changes_since with a copy of every entry, since the iterator's
// views die as it advances; Ingest is ingest alone. Both databases hold the
// whole key set, and the puts overwrite it. Snaps asks ingest for a snapshot at
// every unit boundary, as a follower does above the committed position; without,
// it takes none. Drop is destroying those snapshots, oldest first, as the
// committed position passes them. It leaves the caches cold for the next
// slice's read, so Read rows take no snapshots.

enum class Stage { Read, Ingest, Drop };

// One slice, copied out of a ChangeBatch.
class OwnedSlice {
public:
  void assign(const bytecask::ChangeBatch &batch) {
    header_ = batch.header;
    bytes_.clear();
    entries_.clear();
  }

  void append(const bytecask::DataEntryView &e) {
    entries_.push_back({e.sequence, e.entry_type, e.key.size(), e.value.size()});
    bytes_.insert(bytes_.end(), e.key.begin(), e.key.end());
    bytes_.insert(bytes_.end(), e.value.begin(), e.value.end());
  }

  [[nodiscard]] auto header() const -> const bytecask::ChangeHeader & {
    return header_;
  }

  // Borrows from this slice; valid until the next assign or append.
  [[nodiscard]] auto views() const -> std::vector<bytecask::DataEntryView> {
    std::vector<bytecask::DataEntryView> out;
    out.reserve(entries_.size());
    auto rest = std::span<const std::byte>{bytes_};
    for (const auto &e : entries_) {
      out.push_back({e.sequence, e.type, rest.first(e.key_size),
                     rest.subspan(e.key_size, e.value_size)});
      rest = rest.subspan(e.key_size + e.value_size);
    }
    return out;
  }

private:
  struct Entry {
    std::uint64_t sequence;
    bytecask::EntryType type;
    std::size_t key_size;
    std::size_t value_size;
  };
  bytecask::ChangeHeader header_{};
  std::vector<std::byte> bytes_;
  std::vector<Entry> entries_;
};

// Reads the leader's history above the follower's position into `slice`.
void read_slice(const bytecask::DB &leader, std::uint64_t position,
                std::size_t max_bytes, OwnedSlice &slice) {
  const auto snap = leader.snapshot();
  auto batch = leader.changes_since(snap, position, max_bytes);
  slice.assign(batch);
  for (const auto &e : batch.entries) slice.append(e);
}

template <typename A, Stage Timed, int UnitOps, int Units, bool Snaps>
void BM_Replicate(benchmark::State &state) {
  static_assert(Snaps ? Timed != Stage::Read : Timed != Stage::Drop);
  static auto keys = A::generate_keys(kDatasetSize);
  static auto val = make_value();
  auto leader = A::open_populated("leader", keys, val);
  const TmpDir follower_dir{"follower"};
  auto follower_options = A::open_options();
  follower_options.initial_mode = bytecask::Mode::Follower;
  auto follower = bytecask::DB::open(follower_dir.path, follower_options);

  constexpr std::size_t kCatchUpBytes = std::size_t{4} << 20;
  OwnedSlice slice;
  while (follower.durable_sequence() < leader.engine.durable_sequence()) {
    read_slice(leader.engine, follower.durable_sequence(), kCatchUpBytes,
               slice);
    follower.ingest(slice.header(), slice.views());
  }

  std::size_t idx = 0;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);
  std::vector<bytecask::Snapshot> snaps;

  for (auto _ : state) {
    for (int u = 0; u < Units; ++u) {
      bytecask::WriteOptions wo;
      wo.sync = u + 1 == Units;
      bytecask::WritePlan unit;
      for (int i = 0; i < UnitOps; ++i)
        unit.put(bc_key(keys[idx++ * kKeyStride % keys.size()]), bc_val(val));
      (void)leader.engine.apply_batch(wo, std::move(unit));
    }

    const auto t0 = std::chrono::high_resolution_clock::now();
    read_slice(leader.engine, follower.durable_sequence(),
               bytecask::kUnlimitedBytes, slice);
    const auto t1 = std::chrono::high_resolution_clock::now();
    const auto views = slice.views();
    const auto t2 = std::chrono::high_resolution_clock::now();
    follower.ingest(slice.header(), views, 0, Snaps ? &snaps : nullptr);
    const auto t3 = std::chrono::high_resolution_clock::now();

    if (follower.durable_sequence() != leader.engine.durable_sequence() ||
        snaps.size() != (Snaps ? std::size_t{Units} : 0)) {
      state.SkipWithError("the follower did not take the whole slice");
      break;
    }
    const auto t4 = std::chrono::high_resolution_clock::now();
    for (auto &s : snaps) {
      const auto dropped = std::move(s);
    }
    const auto t5 = std::chrono::high_resolution_clock::now();
    snaps.clear();
    const auto elapsed = Timed == Stage::Read     ? t1 - t0
                         : Timed == Stage::Ingest ? t3 - t2
                                                  : t5 - t4;
    const auto ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
    state.SetIterationTime(ns / 1e9);
    if (samples.size() < kMaxSamples) samples.push_back(ns);
  }

  const auto ops = static_cast<int64_t>(state.iterations()) * Units * UnitOps;
  state.SetItemsProcessed(ops);
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(ops), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ──────────────────────────── Range ──────────────────────────────────────────

template <typename A, int RangeLen> void BM_Range(benchmark::State &state) {
  static auto keys = A::generate_keys(kDatasetSize);
  static auto val = make_value();
  static auto db = A::open_populated("range", keys, val);
  const PoolHitRatio<A, typename A::Db> pool_ratio{db};

  std::size_t idx = 0;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto &start_key = keys[idx % keys.size()];
    const auto t0 = std::chrono::high_resolution_clock::now();
    A::range(db, start_key, RangeLen);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * RangeLen);
  state.counters["scans_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
  pool_ratio.attach(state);
}

// ──────────────────────────── Mixed ──────────────────────────────────────────
// 80% get / 10% put / 10% del

template <typename A, bool Sync> void BM_Mixed(benchmark::State &state) {
  static auto keys = A::generate_keys(kDatasetSize);
  static auto val = make_value();
  static auto db = A::open_populated("mixed", keys, val);

  // idx must be static — see the identical fix and rationale in BM_Del.
  // Currently unregistered (no BENCHMARK(BM_Mixed<...>) call), so this has
  // not corrupted a published number, but the bug is the same shape.
  static std::size_t idx = 0;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto &k = keys[idx % keys.size()];
    const auto op = idx % 10; // 0–7: get, 8: put, 9: del
    const auto t0 = std::chrono::high_resolution_clock::now();
    if (op <= 7) {
      A::get(db, k);
    } else if (op == 8) {
      A::put(db, k, val, Sync);
    } else {
      A::del(db, k, Sync);
    }
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ──────────────────────────── Mixed Batch ────────────────────────────────────
// Measures atomic batch throughput: kBatchSize ops (90% put / 10% del) per
// iteration, amortising lock acquisition and fsync across the batch.

template <typename A, bool Sync> void BM_MixedBatch(benchmark::State &state) {
  static auto keys = A::generate_keys(kDatasetSize);
  static auto val = make_value();
  static auto db = A::open_populated("batch", keys, val);

  std::size_t idx = 0;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto t0 = std::chrono::high_resolution_clock::now();
    A::apply_batch(db, keys, val, idx, kBatchSize, Sync);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    idx += kBatchSize;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) *
                          kBatchSize);
  state.counters["ops_per_us"] =
      benchmark::Counter(static_cast<double>(state.iterations()) * kBatchSize,
                         benchmark::Counter::kIsRate);
  state.counters["batches_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ──────────────────────────── Mixed (multithreaded) ──────────────────────────
// Same 80/10/10 mix but with N threads sharing one DB instance.
// Google Benchmark's ->Threads(N) runs N copies of this function in parallel;
// each thread gets its own State. Shared state is created once (static) and
// reused across calibration calls to avoid expensive re-population.

template <typename A, bool Sync> void BM_MixedMT(benchmark::State &state) {
  static std::vector<std::string> shared_keys = A::generate_keys(kDatasetSize);
  static std::vector<std::byte> shared_val = make_value();
  static auto shared_db =
      std::make_unique<typename A::Db>("mixed_mt", &shared_keys, &shared_val);

  // Per-thread index offset to spread key access across threads.
  const auto thread_offset =
      static_cast<std::size_t>(state.thread_index()) * (kDatasetSize / 8);
  std::size_t idx = thread_offset;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto &k = shared_keys[idx % shared_keys.size()];
    const auto op = idx % 10; // 0–7: get, 8: put, 9: del
    const auto t0 = std::chrono::high_resolution_clock::now();
    if (op <= 7) {
      A::get(*shared_db, k);
    } else if (op == 8) {
      A::put(*shared_db, k, shared_val, Sync);
    } else {
      A::del(*shared_db, k, Sync);
    }
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ────────────────────────── Get (multithreaded) ───────────────────────────
// N threads each issuing continuous gets against a shared pre-populated DB.
// Measures read throughput scaling and tail latency under concurrency.

template <typename A> void BM_GetMT(benchmark::State &state) {
  static std::vector<std::string> shared_keys = A::generate_keys(kDatasetSize);
  static std::vector<std::byte> shared_val = make_value();
  static auto shared_db =
      std::make_unique<typename A::Db>("get_mt", &shared_keys, &shared_val);
  const PoolHitRatio<A, typename A::Db> pool_ratio{*shared_db};

  const auto thread_offset =
      static_cast<std::size_t>(state.thread_index()) * (kDatasetSize / 8);
  std::size_t idx = thread_offset;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto &k = shared_keys[idx % shared_keys.size()];
    const auto t0 = std::chrono::high_resolution_clock::now();
    A::get(*shared_db, k);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
  pool_ratio.attach(state);
}

// ────────────────────────── Put (multithreaded) ───────────────────────────
// N threads each issuing continuous puts against a shared DB instance.
// Measures the per-thread put throughput and tail latency under concurrency.
// The Sync template parameter controls fdatasync behaviour (Gw always syncs,
// others choose per WriteOptions).

template <typename A, bool Sync> void BM_PutMT(benchmark::State &state) {
  static std::vector<std::string> shared_keys = A::generate_keys(kDatasetSize);
  static std::vector<std::byte> shared_val = make_value();
  static auto shared_db =
      std::make_unique<typename A::Db>("put_mt", nullptr, nullptr);

  const auto thread_offset =
      static_cast<std::size_t>(state.thread_index()) * (kDatasetSize / 8);
  std::size_t idx = thread_offset;
  std::vector<double> samples;
  samples.reserve(std::min(kMaxSamples, std::size_t{10000}));

  for (auto _ : state) {
    const auto &k = shared_keys[idx % shared_keys.size()];
    const auto t0 = std::chrono::high_resolution_clock::now();
    A::put(*shared_db, k, shared_val, Sync);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ──────────── PutMT with periodic sync (timed durability) ────────────────────
// Each thread writes NoSync and issues one Sync put when ≥50 ms have elapsed
// since its last sync. Measures write throughput under a realistic "periodic
// durability" pattern. Group commit amortises the fdatasync calls that land
// in the same window.

template <typename A>
void BM_PutMT_PeriodicSync(benchmark::State &state) {
  static std::vector<std::string> shared_keys =
      A::generate_keys(kDatasetSize);
  static std::vector<std::byte> shared_val = make_value();
  static auto shared_db =
      std::make_unique<typename A::Db>("put_mt_ps", nullptr, nullptr);

  constexpr auto kSyncInterval = std::chrono::milliseconds{50};

  const auto thread_offset =
      static_cast<std::size_t>(state.thread_index()) * (kDatasetSize / 8);
  std::size_t idx = thread_offset;
  std::vector<double> samples;
  samples.reserve(std::min(kMaxSamples, std::size_t{10000}));

  auto last_sync = std::chrono::steady_clock::now();

  for (auto _ : state) {
    const auto &k = shared_keys[idx % shared_keys.size()];
    auto now = std::chrono::steady_clock::now();
    bool do_sync = (now - last_sync) >= kSyncInterval;
    const auto t0 = std::chrono::high_resolution_clock::now();
    A::put(*shared_db, k, shared_val, do_sync);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (do_sync) last_sync = now;
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);
}

// ──────────── ReadWhileWriting (read throughput with background writer) ────
// N reader threads benchmarked while a single background writer continuously
// puts keys. Isolates read throughput under write pressure — the writer does
// not compete for benchmark iterations, so read ops/s is not diluted by
// write cost.

template <typename A, bool Sync>
void BM_ReadWhileWriting(benchmark::State &state) {
  static std::vector<std::string> shared_keys = A::generate_keys(kDatasetSize);
  static std::vector<std::byte> shared_val = make_value();
  static auto shared_db = std::make_unique<typename A::Db>(
      "rww", &shared_keys, &shared_val);
  static std::atomic<bool> writer_stop{false};
  static std::thread writer_thread;

  // Start background writer per benchmark invocation (thread 0 only).
  if (state.thread_index() == 0) {
    writer_stop.store(false, std::memory_order_relaxed);
    writer_thread = std::thread([] {
      std::size_t wi = 0;
      while (!writer_stop.load(std::memory_order_relaxed)) {
        const auto &k = shared_keys[wi % shared_keys.size()];
        A::put(*shared_db, k, shared_val, Sync);
        ++wi;
      }
    });
  }

  const auto thread_offset =
      static_cast<std::size_t>(state.thread_index()) * (kDatasetSize / 8);
  std::size_t idx = thread_offset;
  std::vector<double> samples;
  samples.reserve(kMaxSamples);

  for (auto _ : state) {
    const auto &k = shared_keys[idx % shared_keys.size()];
    const auto t0 = std::chrono::high_resolution_clock::now();
    A::get(*shared_db, k);
    const auto t1 = std::chrono::high_resolution_clock::now();
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
    ++idx;
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["ops_per_us"] = benchmark::Counter(
      static_cast<double>(state.iterations()), benchmark::Counter::kIsRate);
  attach_jitter(state, samples);

  // Stop background writer (thread 0 only); DB persists across calibration.
  if (state.thread_index() == 0) {
    writer_stop.store(true, std::memory_order_relaxed);
    writer_thread.join();
  }
}

// ──────────── CAS (Compare-And-Swap) multithreaded ──────────────────────────
// N threads concurrently read-modify-write 100 stock counters using optimistic
// concurrency control. Each iteration is one successful CAS; retries on
// conflict are counted but not benchmarked as separate iterations.

template <typename CasAdapter, bool Sync>
void BM_CasMT(benchmark::State &state) {
  static auto shared_db =
      std::make_unique<typename CasAdapter::Db>("cas_mt");

  std::mt19937 rng{static_cast<unsigned>(state.thread_index()) * 31337u + 42u};
  std::uniform_int_distribution<int> key_dist{0, kCasStockItems - 1};

  std::vector<double> samples;
  samples.reserve(kMaxSamples);
  std::uint64_t total_attempts = 0;

  for (auto _ : state) {
    const auto &key =
        shared_db->stock_keys[static_cast<std::size_t>(key_dist(rng))];
    const auto t0 = std::chrono::high_resolution_clock::now();
    auto attempts = CasAdapter::template cas_increment<Sync>(*shared_db, key);
    const auto t1 = std::chrono::high_resolution_clock::now();

    total_attempts += attempts;
    if (samples.size() < kMaxSamples)
      samples.push_back(static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
  }

  auto iters = static_cast<double>(state.iterations());
  auto attempts = static_cast<double>(total_attempts);
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["successful_ops_per_us"] =
      benchmark::Counter(iters, benchmark::Counter::kIsRate);
  state.counters["total_attempts_per_us"] =
      benchmark::Counter(attempts, benchmark::Counter::kIsRate);
  state.counters["conflict_rate"] = benchmark::Counter(
      (attempts - iters) / attempts, benchmark::Counter::kAvgThreads);
  state.counters["avg_attempts"] = benchmark::Counter(
      attempts / iters, benchmark::Counter::kAvgThreads);
  attach_jitter(state, samples);
}

// ──────────── Parallel Recovery ──────────────────────────────────────────────
// Measures a cold start with varying thread counts: every file of the
// database is evicted from the page cache before each timed open, so the hint
// files come off the device, as they do after a reboot or on a new node.
// Uses kDatasetSize keys with 1-byte values so hint-file parsing dominates.

static constexpr std::uint64_t kParRecoveryThreshold = 4ULL * 1024 * 1024;

namespace {
struct ParRecoverySetup {
  TmpDir dir{"par_recovery"};

  ParRecoverySetup() {
    auto db = bytecask::DB::open(dir.path, {.max_file_bytes = kParRecoveryThreshold});
    static constexpr std::size_t kPopulateBatchSize = 100;
    static constexpr std::array prefixes = {
        "user::", "order::", "session::", "invoice::", "product::"};
    static const std::vector<std::byte> tiny_val{std::byte{0x42}};
    bytecask::WriteOptions wo;
    wo.sync = false;

    std::size_t written = 0;
    for (const auto *pfx : prefixes) {
      const auto per_prefix = kDatasetSize / prefixes.size();
      for (std::size_t i = 0; i < per_prefix; i += kPopulateBatchSize) {
        auto end = std::min(i + kPopulateBatchSize, per_prefix);
        bytecask::WritePlan plan;
        for (std::size_t j = i; j < end; ++j) {
          char buf[64];
          plan.put(make_key(buf, sizeof(buf), pfx, j), bc_val(tiny_val));
        }
        written += end - i;
        wo.sync = (written == kDatasetSize);
        (void)db.apply_batch(wo, std::move(plan));
      }
    }
    // db destructs here — seals active file, writes all hint files.
  }
};

// Drops every file in dir from the page cache. posix_fadvise needs no
// privileges, unlike /proc/sys/vm/drop_caches, but it only drops clean pages
// that no process maps: each file is synced first, and the DB is closed.
// `fincore <dir>/*` shows what is still resident.
void evict_from_page_cache(const std::filesystem::path &dir) {
  for (const auto &e : std::filesystem::directory_iterator{dir}) {
    const auto fd = ::open(e.path().c_str(), O_RDONLY | O_CLOEXEC);
    if (fd == -1) continue;
    (void)::fdatasync(fd);
    (void)::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    ::close(fd);
  }
}

auto &par_recovery_setup() {
  static ParRecoverySetup instance;
  return instance;
}
} // namespace

void BM_RecoveryParallel(benchmark::State &state) {
  auto &setup = par_recovery_setup();
  auto threads = static_cast<unsigned>(state.range(0));

  struct Handle {
    bytecask::DB db;
    explicit Handle(const std::filesystem::path &p, std::uint64_t th,
                    unsigned t)
        : db{bytecask::DB::open(p, {.max_file_bytes = th, .recovery_threads = t})} {}
  };

  std::unique_ptr<Handle> handle;

  // Eviction runs inside the pause that closing the DB already needs: a
  // PauseTiming/ResumeTiming pair of its own costs 30-45 ms per measurement
  // at these iteration counts.
  evict_from_page_cache(setup.dir.path);
  for (auto _ : state) {
    handle = std::make_unique<Handle>(setup.dir.path,
                                     kParRecoveryThreshold, threads);
    state.PauseTiming();
    handle.reset();
    evict_from_page_cache(setup.dir.path);
    state.ResumeTiming();
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
  state.counters["recovery_threads"] = static_cast<double>(threads);
  state.counters["num_keys"] = static_cast<double>(kDatasetSize);
}

namespace {
// The sequence in a data file's first header: files are written in its order.
auto first_sequence(const std::filesystem::path &p) -> std::uint64_t {
  std::array<char, 8> b{};
  std::ifstream f{p, std::ios::binary};
  f.read(b.data(), std::ssize(b));
  std::uint64_t v = 0;
  for (auto i = b.size(); i-- > 0;)
    v = (v << 8) | static_cast<unsigned char>(b[i]);
  return v;
}
} // namespace

// Open after a crash, from a cold page cache: the file that was active has no
// hint, so open writes it back in place and syncs it (#231), then indexes it.
// A clean close writes that hint, so the setup removes it. Each iteration
// restores the directory to that state: the one hint-less file, and none of
// the files later opens created.
void BM_OpenHintless(benchmark::State &state) {
  TmpDir dir{"open_hintless"};
  {
    auto db = bytecask::DB::open(dir.path);
    static constexpr std::size_t kBatch = 100;
    static const std::vector<std::byte> val(32, std::byte{0x42});
    for (std::size_t i = 0; i < kDatasetSize; i += kBatch) {
      bytecask::WritePlan plan;
      for (std::size_t j = i; j < std::min(i + kBatch, kDatasetSize); ++j) {
        char buf[64];
        plan.put(make_key(buf, sizeof(buf), "user::", j), bc_val(val));
      }
      (void)db.apply_batch({.sync = false}, std::move(plan));
    }
  }
  std::filesystem::path hintless;
  for (const auto &e : std::filesystem::directory_iterator{dir.path})
    if (e.path().extension() == ".data" &&
        (hintless.empty() || first_sequence(e.path()) > first_sequence(hintless)))
      hintless = e.path();
  auto hint = hintless;
  std::filesystem::remove(hint.replace_extension(".hint"));
  std::set<std::filesystem::path> crashed;
  for (const auto &e : std::filesystem::directory_iterator{dir.path})
    crashed.insert(e.path());
  const auto restore = [&] {
    for (const auto &e : std::filesystem::directory_iterator{dir.path})
      if (!crashed.contains(e.path())) std::filesystem::remove(e.path());
    evict_from_page_cache(dir.path);
  };

  restore();
  for (auto _ : state) {
    { auto db = bytecask::DB::open(dir.path); }
    state.PauseTiming();
    restore();
    state.ResumeTiming();
  }
  state.counters["hintless_bytes"] =
      static_cast<double>(std::filesystem::file_size(hintless));
  state.counters["num_keys"] = static_cast<double>(kDatasetSize);
}

// What a vacuum costs a writer beside it: one thread puts random keys with
// sync = false while another compacts a file of kDatasetSize keys, 45% of them
// live. The time reported is the longest put of the vacuum; the
// percentiles are over every put. The active file never fills, so no put
// waits for a rotation.
void BM_PutDuringVacuum(benchmark::State &state) {
  static const std::vector<std::byte> val(kValueSize, std::byte{0x42});
  const auto load = [](bytecask::DB &db, auto &&wanted) {
    static constexpr std::size_t kBatch = 100;
    for (std::size_t i = 0; i < kDatasetSize; i += kBatch) {
      bytecask::WritePlan plan;
      for (std::size_t j = i; j < std::min(i + kBatch, kDatasetSize); ++j) {
        char buf[64];
        if (wanted(j)) plan.put(make_key(buf, sizeof(buf), "user::", j), bc_val(val));
      }
      (void)db.apply_batch({.sync = false}, std::move(plan));
    }
    (void)db.create_manifest();  // seals the file
  };
  std::vector<double> samples;
  double vacuum_ms = 0;
  for (auto _ : state) {
    TmpDir dir{"put_during_vacuum"};
    auto db = bytecask::DB::open(dir.path, {.max_file_bytes = std::uint64_t{2} << 30});
    load(db, [](std::size_t) { return true; });
    load(db, [](std::size_t j) { return j % 20 < 11; });

    std::atomic<bool> vacuuming{false};
    std::atomic<bool> stop{false};
    std::chrono::nanoseconds longest{0};
    std::thread writer{[&] {
      std::mt19937_64 rng{42};
      while (!stop.load()) {
        char buf[64];
        const auto key = make_key(buf, sizeof(buf), "user::", rng() % kDatasetSize);
        const auto counted = vacuuming.load();
        const auto start = std::chrono::steady_clock::now();
        db.put({.sync = false}, key, bc_val(val));
        const auto took = std::chrono::steady_clock::now() - start;
        if (!counted) continue;
        longest = std::max<std::chrono::nanoseconds>(longest, took);
        samples.push_back(static_cast<double>(
            std::chrono::nanoseconds{took}.count()));
      }
    }};
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    vacuuming.store(true);
    const auto start = std::chrono::steady_clock::now();
    const auto compacted = db.vacuum({.fragmentation_threshold = 0.5});
    vacuum_ms += std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - start).count();
    stop.store(true);
    writer.join();
    if (!compacted) state.SkipWithError("nothing was compacted");
    state.SetIterationTime(std::chrono::duration<double>(longest).count());
  }
  attach_jitter(state, samples);
  state.counters["vacuum_ms"] =
      benchmark::Counter(vacuum_ms, benchmark::Counter::kAvgIterations);
  state.counters["num_keys"] = static_cast<double>(kDatasetSize);
}

// ===========================================================================
// Registration
// clang-format off
// ===========================================================================

// All benchmarks use wall-clock time so that I/O-wait (fdatasync) is
// reflected in throughput counters instead of being hidden by CPU-time.
#define BENCH(...) BENCHMARK(__VA_ARGS__)->UseRealTime()

using Bc  = BcAdapter;        // buffer pool, warmed (default read path)
using BcMmap = BcMmapAdapter;    // mmap (explicit comparison)
using BcPread = BcPreadAdapter;  // pread (explicit comparison)

// BcAdapter on random UUIDv4 keys, against RdbUuid.
struct BcUuidAdapter : BcAdapter {
  static auto generate_keys(std::size_t n) { return generate_uuid_keys(n); }
};
using BcUuid = BcUuidAdapter;
#ifndef BENCH_NO_ROCKSDB
using Rdb = RdbAdapter<true>;
using RdbNC = RdbAdapter<false>;

// RdbAdapter on random UUIDv4 keys, against BcUuid.
struct RdbUuidAdapter : RdbAdapter<true> {
  static auto generate_keys(std::size_t n) { return generate_uuid_keys(n); }
};
using RdbUuid = RdbUuidAdapter;
#endif

// -- Single Threaded Tests ---
// --- ByteCaskDB ---
BENCH(BM_Put<Bc, false>)          ->Name("ByteCaskDB/Put/NoSync")->Iterations(kDatasetSize);
BENCH(BM_Put<Bc, true>)           ->Name("ByteCaskDB/Put/Sync");
BENCH(BM_Del<Bc, true>)           ->Name("ByteCaskDB/Del/Sync");
BENCH(BM_Get<Bc>)                 ->Name("ByteCaskDB/Get");
BENCH(BM_Range<Bc, kRangeLen>)    ->Name("ByteCaskDB/Range50");
BENCH(BM_CountRange<Bc, 0, false>)    ->Name("ByteCaskDB/CountRange/Count/0");
BENCH(BM_CountRange<Bc, 0, true>)     ->Name("ByteCaskDB/CountRange/Walk/0");
BENCH(BM_CountRange<Bc, 1, false>)    ->Name("ByteCaskDB/CountRange/Count/1");
BENCH(BM_CountRange<Bc, 1, true>)     ->Name("ByteCaskDB/CountRange/Walk/1");
BENCH(BM_CountRange<Bc, 10, false>)   ->Name("ByteCaskDB/CountRange/Count/10");
BENCH(BM_CountRange<Bc, 10, true>)    ->Name("ByteCaskDB/CountRange/Walk/10");
BENCH(BM_CountRange<Bc, 1000, false>) ->Name("ByteCaskDB/CountRange/Count/1000");
BENCH(BM_CountRange<Bc, 1000, true>)  ->Name("ByteCaskDB/CountRange/Walk/1000");
BENCH(BM_CountRange<Bc, 1024, false>) ->Name("ByteCaskDB/CountRange/Count/1024");
BENCH(BM_CountRange<Bc, 1024, true>)  ->Name("ByteCaskDB/CountRange/Walk/1024");
BENCHMARK(BM_RangeGuard<Bc, 1, false>)     ->Name("ByteCaskDB/RangeGuard/Commit/1")->UseManualTime();
BENCHMARK(BM_RangeGuard<Bc, 10, false>)    ->Name("ByteCaskDB/RangeGuard/Commit/10")->UseManualTime();
BENCHMARK(BM_RangeGuard<Bc, 40000, false>) ->Name("ByteCaskDB/RangeGuard/Commit/40000")->UseManualTime();
BENCHMARK(BM_RangeGuard<Bc, 1, true>)      ->Name("ByteCaskDB/RangeGuard/Conflict/1")->UseManualTime();
BENCHMARK(BM_RangeGuard<Bc, 10, true>)     ->Name("ByteCaskDB/RangeGuard/Conflict/10")->UseManualTime();
BENCHMARK(BM_RangeGuard<Bc, 40000, true>)  ->Name("ByteCaskDB/RangeGuard/Conflict/40000")->UseManualTime();
// Fixed iteration counts, so both bases do the same work on a fresh database.
BENCHMARK(BM_PlanBase<Bc, PlanBase::Snapshot, 1, false>)->Name("ByteCaskDB/PlanBase/Update/Snapshot/1")->UseManualTime()->Iterations(100000);
BENCHMARK(BM_PlanBase<Bc, PlanBase::ReadPoint, 1, false>)->Name("ByteCaskDB/PlanBase/Update/ReadPoint/1")->UseManualTime()->Iterations(100000);
BENCHMARK(BM_PlanBase<Bc, PlanBase::Snapshot, 100, false>)->Name("ByteCaskDB/PlanBase/Update/Snapshot/100")->UseManualTime()->Iterations(2500);
BENCHMARK(BM_PlanBase<Bc, PlanBase::ReadPoint, 100, false>)->Name("ByteCaskDB/PlanBase/Update/ReadPoint/100")->UseManualTime()->Iterations(2500);
BENCHMARK(BM_PlanBase<Bc, PlanBase::Snapshot, 1, true>)->Name("ByteCaskDB/PlanBase/Insert/Snapshot/1")->UseManualTime()->Iterations(100000);
BENCHMARK(BM_PlanBase<Bc, PlanBase::ReadPoint, 1, true>)->Name("ByteCaskDB/PlanBase/Insert/ReadPoint/1")->UseManualTime()->Iterations(100000);
BENCHMARK(BM_PlanBase<Bc, PlanBase::Snapshot, 100, true>)->Name("ByteCaskDB/PlanBase/Insert/Snapshot/100")->UseManualTime()->Iterations(2500);
BENCHMARK(BM_PlanBase<Bc, PlanBase::ReadPoint, 100, true>)->Name("ByteCaskDB/PlanBase/Insert/ReadPoint/100")->UseManualTime()->Iterations(2500);
BENCHMARK(BM_RangeGuard<Bc, 1, false, PlanBase::ReadPoint>)->Name("ByteCaskDB/RangeGuard/ReadPoint/1")->UseManualTime();
BENCHMARK(BM_RangeGuard<Bc, 10, false, PlanBase::ReadPoint>)->Name("ByteCaskDB/RangeGuard/ReadPoint/10")->UseManualTime();
BENCHMARK(BM_RangeGuard<Bc, 40000, false, PlanBase::ReadPoint>)->Name("ByteCaskDB/RangeGuard/ReadPoint/40000")->UseManualTime();
// Fixed iteration counts: every iteration syncs the leader and the follower,
// and a count derived from the Read stage alone would run for hours.
BENCHMARK(BM_Replicate<Bc, Stage::Read, 1, 1, false>)->Name("ByteCaskDB/Replicate/Read/1x1")->UseManualTime()->Iterations(1000);
BENCHMARK(BM_Replicate<Bc, Stage::Read, 1, 10, false>)->Name("ByteCaskDB/Replicate/Read/10x1")->UseManualTime()->Iterations(1000);
BENCHMARK(BM_Replicate<Bc, Stage::Read, 1, 100, false>)->Name("ByteCaskDB/Replicate/Read/100x1")->UseManualTime()->Iterations(500);
BENCHMARK(BM_Replicate<Bc, Stage::Read, 10, 100, false>)->Name("ByteCaskDB/Replicate/Read/100x10")->UseManualTime()->Iterations(200);
BENCHMARK(BM_Replicate<Bc, Stage::Read, 1, 1000, false>)->Name("ByteCaskDB/Replicate/Read/1000x1")->UseManualTime()->Iterations(200);
BENCHMARK(BM_Replicate<Bc, Stage::Read, 1, 10000, false>)->Name("ByteCaskDB/Replicate/Read/10000x1")->UseManualTime()->Iterations(30);
BENCHMARK(BM_Replicate<Bc, Stage::Ingest, 1, 1, true>)->Name("ByteCaskDB/Replicate/Ingest/Snaps/1x1")->UseManualTime()->Iterations(1000);
BENCHMARK(BM_Replicate<Bc, Stage::Ingest, 1, 10, true>)->Name("ByteCaskDB/Replicate/Ingest/Snaps/10x1")->UseManualTime()->Iterations(1000);
BENCHMARK(BM_Replicate<Bc, Stage::Ingest, 1, 100, true>)->Name("ByteCaskDB/Replicate/Ingest/Snaps/100x1")->UseManualTime()->Iterations(500);
BENCHMARK(BM_Replicate<Bc, Stage::Ingest, 10, 100, true>)->Name("ByteCaskDB/Replicate/Ingest/Snaps/100x10")->UseManualTime()->Iterations(200);
BENCHMARK(BM_Replicate<Bc, Stage::Ingest, 1, 1000, true>)->Name("ByteCaskDB/Replicate/Ingest/Snaps/1000x1")->UseManualTime()->Iterations(200);
BENCHMARK(BM_Replicate<Bc, Stage::Ingest, 1, 1000, false>)->Name("ByteCaskDB/Replicate/Ingest/NoSnaps/1000x1")->UseManualTime()->Iterations(200);
BENCHMARK(BM_Replicate<Bc, Stage::Ingest, 1, 10000, false>)->Name("ByteCaskDB/Replicate/Ingest/NoSnaps/10000x1")->UseManualTime()->Iterations(30);
BENCHMARK(BM_Replicate<Bc, Stage::Drop, 1, 1, true>)->Name("ByteCaskDB/Replicate/Drop/1x1")->UseManualTime()->Iterations(1000);
BENCHMARK(BM_Replicate<Bc, Stage::Drop, 1, 10, true>)->Name("ByteCaskDB/Replicate/Drop/10x1")->UseManualTime()->Iterations(1000);
BENCHMARK(BM_Replicate<Bc, Stage::Drop, 1, 100, true>)->Name("ByteCaskDB/Replicate/Drop/100x1")->UseManualTime()->Iterations(500);
BENCHMARK(BM_Replicate<Bc, Stage::Drop, 10, 100, true>)->Name("ByteCaskDB/Replicate/Drop/100x10")->UseManualTime()->Iterations(200);
BENCHMARK(BM_Replicate<Bc, Stage::Drop, 1, 1000, true>)->Name("ByteCaskDB/Replicate/Drop/1000x1")->UseManualTime()->Iterations(200);
BENCH(BM_MixedBatch<Bc, true>)      ->Name("ByteCaskDB/MixedBatch/Sync");

// --- mmap read path, the bar for the pool's hit path ---
// WASM has no mmap; there the bar is pread, which crosses into JS per read.
#ifndef __EMSCRIPTEN__
BENCH(BM_Get<BcMmap>)             ->Name("ByteCaskDB_Mmap/Get");
BENCH(BM_Range<BcMmap, kRangeLen>)->Name("ByteCaskDB_Mmap/Range50");
#else
BENCH(BM_Get<BcPread>)             ->Name("ByteCaskDB_Pread/Get");
BENCH(BM_Range<BcPread, kRangeLen>)->Name("ByteCaskDB_Pread/Range50");
#endif

// --- RocksDB with UUIDv4 keys ---
#ifndef BENCH_NO_ROCKSDB
BENCH(BM_Get<RdbUuid>)              ->Name("RocksDB_UUIDv4/Get");
#endif

// --- ByteCaskDB with UUIDv4 keys ---
BENCH(BM_Get<BcUuid>)               ->Name("ByteCaskDB_UUIDv4/Get");

// --- RocksDB ---
#ifndef BENCH_NO_ROCKSDB
BENCH(BM_Put<Rdb, false>)          ->Name("RocksDB/Put/NoSync")->Iterations(kDatasetSize);
BENCH(BM_Put<Rdb, true>)           ->Name("RocksDB/Put/Sync");
BENCH(BM_Del<Rdb, true>)           ->Name("RocksDB/Del/Sync");
BENCH(BM_Get<Rdb>)                 ->Name("RocksDB/Get");
BENCH(BM_Range<Rdb, kRangeLen>)    ->Name("RocksDB/Range50");
BENCH(BM_MixedBatch<Rdb, true>)    ->Name("RocksDB/MixedBatch/Sync");
#endif

// --- Recovery from 1 thread to 16 ---
BENCH(BM_RecoveryParallel)->Name("ByteCaskDB/Recovery")->ArgName("threads")->Arg(1) ->Unit(benchmark::kSecond);
#ifndef BENCH_NO_MT
BENCH(BM_RecoveryParallel)->Name("ByteCaskDB/Recovery")->ArgName("threads")->Arg(2) ->Unit(benchmark::kSecond);
BENCH(BM_RecoveryParallel)->Name("ByteCaskDB/Recovery")->ArgName("threads")->Arg(4) ->Unit(benchmark::kSecond);
BENCH(BM_RecoveryParallel)->Name("ByteCaskDB/Recovery")->ArgName("threads")->Arg(8) ->Unit(benchmark::kSecond);
BENCH(BM_RecoveryParallel)->Name("ByteCaskDB/Recovery")->ArgName("threads")->Arg(16)->Unit(benchmark::kSecond);
#endif
BENCH(BM_OpenHintless)->Name("ByteCaskDB/OpenHintless")->Unit(benchmark::kMillisecond);
BENCHMARK(BM_PutDuringVacuum)->Name("ByteCaskDB/PutDuringVacuum")->UseManualTime()->Iterations(3)->Unit(benchmark::kMillisecond);
#ifndef BENCH_NO_MT

// -- Multithreaded Threaded Tests (LevelDb excluded as it's not optimized for this use case) --
// --- Multithreaded Get (pure read throughput under concurrency) ---
BENCH(BM_GetMT<Bc>)                ->Name("ByteCaskDB/GetMT")           ->Threads(2);
BENCH(BM_GetMT<Bc>)                ->Name("ByteCaskDB/GetMT")           ->Threads(4);
BENCH(BM_GetMT<Bc>)                ->Name("ByteCaskDB/GetMT")           ->Threads(8);
BENCH(BM_GetMT<Bc>)                ->Name("ByteCaskDB/GetMT")           ->Threads(16);
BENCH(BM_GetMT<Bc>)                ->Name("ByteCaskDB/GetMT")           ->Threads(32);
// --- Pread GetMT ---
BENCH(BM_GetMT<BcPread>)           ->Name("ByteCaskDB_Pread/GetMT")     ->Threads(2);
BENCH(BM_GetMT<BcPread>)           ->Name("ByteCaskDB_Pread/GetMT")     ->Threads(4);
BENCH(BM_GetMT<BcPread>)           ->Name("ByteCaskDB_Pread/GetMT")     ->Threads(8);
BENCH(BM_GetMT<BcPread>)           ->Name("ByteCaskDB_Pread/GetMT")     ->Threads(16);
BENCH(BM_GetMT<BcPread>)           ->Name("ByteCaskDB_Pread/GetMT")     ->Threads(32);
// --- mmap GetMT ---
BENCH(BM_GetMT<BcMmap>)            ->Name("ByteCaskDB_Mmap/GetMT")       ->Threads(2);
BENCH(BM_GetMT<BcMmap>)            ->Name("ByteCaskDB_Mmap/GetMT")       ->Threads(4);
BENCH(BM_GetMT<BcMmap>)            ->Name("ByteCaskDB_Mmap/GetMT")       ->Threads(8);
BENCH(BM_GetMT<BcMmap>)            ->Name("ByteCaskDB_Mmap/GetMT")       ->Threads(16);
BENCH(BM_GetMT<BcMmap>)            ->Name("ByteCaskDB_Mmap/GetMT")       ->Threads(32);
#ifndef BENCH_NO_ROCKSDB
BENCH(BM_GetMT<Rdb>)               ->Name("RocksDB/GetMT")           ->Threads(2);
BENCH(BM_GetMT<Rdb>)               ->Name("RocksDB/GetMT")           ->Threads(4);
BENCH(BM_GetMT<Rdb>)               ->Name("RocksDB/GetMT")           ->Threads(8);
BENCH(BM_GetMT<Rdb>)               ->Name("RocksDB/GetMT")           ->Threads(16);
BENCH(BM_GetMT<Rdb>)                ->Name("RocksDB/GetMT")           ->Threads(32);
#endif

// --- ReadAndWriteLoad (read throughput with 1 background writer) ---
BENCH(BM_ReadWhileWriting<Bc, true>)            ->Name("ByteCaskDB/ReadAndWriteLoad/Sync")            ->Threads(2);
BENCH(BM_ReadWhileWriting<Bc, true>)            ->Name("ByteCaskDB/ReadAndWriteLoad/Sync")            ->Threads(4);
BENCH(BM_ReadWhileWriting<Bc, true>)            ->Name("ByteCaskDB/ReadAndWriteLoad/Sync")            ->Threads(8);
BENCH(BM_ReadWhileWriting<Bc, true>)            ->Name("ByteCaskDB/ReadAndWriteLoad/Sync")            ->Threads(16);
BENCH(BM_ReadWhileWriting<Bc, true>)            ->Name("ByteCaskDB/ReadAndWriteLoad/Sync")            ->Threads(32);
// --- Pread ReadAndWriteLoad ---
BENCH(BM_ReadWhileWriting<BcPread, true>)       ->Name("ByteCaskDB_Pread/ReadAndWriteLoad/Sync")       ->Threads(2);
BENCH(BM_ReadWhileWriting<BcPread, true>)       ->Name("ByteCaskDB_Pread/ReadAndWriteLoad/Sync")       ->Threads(4);
BENCH(BM_ReadWhileWriting<BcPread, true>)       ->Name("ByteCaskDB_Pread/ReadAndWriteLoad/Sync")       ->Threads(8);
BENCH(BM_ReadWhileWriting<BcPread, true>)       ->Name("ByteCaskDB_Pread/ReadAndWriteLoad/Sync")       ->Threads(16);
BENCH(BM_ReadWhileWriting<BcPread, true>)       ->Name("ByteCaskDB_Pread/ReadAndWriteLoad/Sync")       ->Threads(32);
#ifndef BENCH_NO_ROCKSDB
BENCH(BM_ReadWhileWriting<Rdb, true>)            ->Name("RocksDB/ReadAndWriteLoad/Sync")            ->Threads(2);
BENCH(BM_ReadWhileWriting<Rdb, true>)            ->Name("RocksDB/ReadAndWriteLoad/Sync")            ->Threads(4);
BENCH(BM_ReadWhileWriting<Rdb, true>)            ->Name("RocksDB/ReadAndWriteLoad/Sync")            ->Threads(8);
BENCH(BM_ReadWhileWriting<Rdb, true>)            ->Name("RocksDB/ReadAndWriteLoad/Sync")            ->Threads(16);
BENCH(BM_ReadWhileWriting<Rdb, true>)            ->Name("RocksDB/ReadAndWriteLoad/Sync")            ->Threads(32);
#endif
// BENCH(BM_ReadWhileWriting<RdbNC, true>)          ->Name("RocksDB/ReadAndWriteLoad/Sync/NoCache")    ->Threads(2);
// BENCH(BM_ReadWhileWriting<RdbNC, true>)          ->Name("RocksDB/ReadAndWriteLoad/Sync/NoCache")    ->Threads(4);
// BENCH(BM_ReadWhileWriting<RdbNC, true>)          ->Name("RocksDB/ReadAndWriteLoad/Sync/NoCache")    ->Threads(8);
// BENCH(BM_ReadWhileWriting<RdbNC, true>)          ->Name("RocksDB/ReadAndWriteLoad/Sync/NoCache")    ->Threads(16);

// --- Multithreaded Put (pure write throughput under concurrency) ---
BENCH(BM_PutMT<Bc, true>)          ->Name("ByteCaskDB/PutMT/Sync")     ->Threads(2) ; 
BENCH(BM_PutMT<Bc, true>)          ->Name("ByteCaskDB/PutMT/Sync")     ->Threads(4) ; 
BENCH(BM_PutMT<Bc, true>)          ->Name("ByteCaskDB/PutMT/Sync")     ->Threads(8) ; 
BENCH(BM_PutMT<Bc, true>)          ->Name("ByteCaskDB/PutMT/Sync")     ->Threads(16); 
BENCH(BM_PutMT<Bc, true>)          ->Name("ByteCaskDB/PutMT/Sync")     ->Threads(32);
BENCH(BM_PutMT<Bc, true>)          ->Name("ByteCaskDB/PutMT/Sync")     ->Threads(64);
// --- Pread PutMT ---
BENCH(BM_PutMT<BcPread, true>)     ->Name("ByteCaskDB_Pread/PutMT/Sync") ->Threads(2) ;
BENCH(BM_PutMT<BcPread, true>)     ->Name("ByteCaskDB_Pread/PutMT/Sync") ->Threads(4) ;
BENCH(BM_PutMT<BcPread, true>)     ->Name("ByteCaskDB_Pread/PutMT/Sync") ->Threads(8) ;
BENCH(BM_PutMT<BcPread, true>)     ->Name("ByteCaskDB_Pread/PutMT/Sync") ->Threads(16);
BENCH(BM_PutMT<BcPread, true>)     ->Name("ByteCaskDB_Pread/PutMT/Sync") ->Threads(32);
BENCH(BM_PutMT<BcPread, true>)     ->Name("ByteCaskDB_Pread/PutMT/Sync") ->Threads(64);
#ifndef BENCH_NO_ROCKSDB
BENCH(BM_PutMT<Rdb, true>)         ->Name("RocksDB/PutMT/Sync")      ->Threads(2) ;
BENCH(BM_PutMT<Rdb, true>)         ->Name("RocksDB/PutMT/Sync")      ->Threads(4) ;
BENCH(BM_PutMT<Rdb, true>)         ->Name("RocksDB/PutMT/Sync")      ->Threads(8) ;
BENCH(BM_PutMT<Rdb, true>)         ->Name("RocksDB/PutMT/Sync")      ->Threads(16);
BENCH(BM_PutMT<Rdb, true>)         ->Name("RocksDB/PutMT/Sync")      ->Threads(32);
BENCH(BM_PutMT<Rdb, true>)         ->Name("RocksDB/PutMT/Sync")      ->Threads(64);
#endif

// --- Multithreaded Put with periodic sync (50 ms interval) ---
BENCH(BM_PutMT_PeriodicSync<Bc>)   ->Name("ByteCaskDB/PutMT/PeriodicSync") ->Threads(2) ;
BENCH(BM_PutMT_PeriodicSync<Bc>)   ->Name("ByteCaskDB/PutMT/PeriodicSync") ->Threads(4) ;
BENCH(BM_PutMT_PeriodicSync<Bc>)   ->Name("ByteCaskDB/PutMT/PeriodicSync") ->Threads(8) ;
BENCH(BM_PutMT_PeriodicSync<Bc>)   ->Name("ByteCaskDB/PutMT/PeriodicSync") ->Threads(16);
BENCH(BM_PutMT_PeriodicSync<Bc>)   ->Name("ByteCaskDB/PutMT/PeriodicSync") ->Threads(32);
BENCH(BM_PutMT_PeriodicSync<Bc>)   ->Name("ByteCaskDB/PutMT/PeriodicSync") ->Threads(64);
#ifndef BENCH_NO_ROCKSDB
BENCH(BM_PutMT_PeriodicSync<Rdb>)  ->Name("RocksDB/PutMT/PeriodicSync")  ->Threads(2) ;
BENCH(BM_PutMT_PeriodicSync<Rdb>)  ->Name("RocksDB/PutMT/PeriodicSync")  ->Threads(4) ;
BENCH(BM_PutMT_PeriodicSync<Rdb>)  ->Name("RocksDB/PutMT/PeriodicSync")  ->Threads(8) ;
BENCH(BM_PutMT_PeriodicSync<Rdb>)  ->Name("RocksDB/PutMT/PeriodicSync")  ->Threads(16);
BENCH(BM_PutMT_PeriodicSync<Rdb>)  ->Name("RocksDB/PutMT/PeriodicSync")  ->Threads(32);
BENCH(BM_PutMT_PeriodicSync<Rdb>)  ->Name("RocksDB/PutMT/PeriodicSync")  ->Threads(64);
#endif

// --- Multithreaded CAS (optimistic concurrency: read-modify-write with conflict retry) ---
using BcCas  = BcCasAdapter;
#ifndef BENCH_NO_ROCKSDB
using RdbCas = RdbCasAdapter;
#endif

BENCH(BM_CasMT<BcCas, false>)  ->Name("ByteCaskDB/CasMT/NoSync") ->Threads(2);
BENCH(BM_CasMT<BcCas, false>)  ->Name("ByteCaskDB/CasMT/NoSync") ->Threads(4);
BENCH(BM_CasMT<BcCas, false>)  ->Name("ByteCaskDB/CasMT/NoSync") ->Threads(8);
BENCH(BM_CasMT<BcCas, false>)  ->Name("ByteCaskDB/CasMT/NoSync") ->Threads(16);
BENCH(BM_CasMT<BcCas, false>)  ->Name("ByteCaskDB/CasMT/NoSync") ->Threads(32);
BENCH(BM_CasMT<BcCas, true>)   ->Name("ByteCaskDB/CasMT/Sync")   ->Threads(2);
BENCH(BM_CasMT<BcCas, true>)   ->Name("ByteCaskDB/CasMT/Sync")   ->Threads(4);
BENCH(BM_CasMT<BcCas, true>)   ->Name("ByteCaskDB/CasMT/Sync")   ->Threads(8);
BENCH(BM_CasMT<BcCas, true>)   ->Name("ByteCaskDB/CasMT/Sync")   ->Threads(16);
BENCH(BM_CasMT<BcCas, true>)   ->Name("ByteCaskDB/CasMT/Sync")   ->Threads(32);
#ifndef BENCH_NO_ROCKSDB
BENCH(BM_CasMT<RdbCas, false>) ->Name("RocksDB/CasMT/NoSync")    ->Threads(2);
BENCH(BM_CasMT<RdbCas, false>) ->Name("RocksDB/CasMT/NoSync")    ->Threads(4);
BENCH(BM_CasMT<RdbCas, false>) ->Name("RocksDB/CasMT/NoSync")    ->Threads(8);
BENCH(BM_CasMT<RdbCas, false>) ->Name("RocksDB/CasMT/NoSync")    ->Threads(16);
BENCH(BM_CasMT<RdbCas, false>) ->Name("RocksDB/CasMT/NoSync")    ->Threads(32);
BENCH(BM_CasMT<RdbCas, true>)  ->Name("RocksDB/CasMT/Sync")      ->Threads(2);
BENCH(BM_CasMT<RdbCas, true>)  ->Name("RocksDB/CasMT/Sync")      ->Threads(4);
BENCH(BM_CasMT<RdbCas, true>)  ->Name("RocksDB/CasMT/Sync")      ->Threads(8);
BENCH(BM_CasMT<RdbCas, true>)  ->Name("RocksDB/CasMT/Sync")      ->Threads(16);
BENCH(BM_CasMT<RdbCas, true>)  ->Name("RocksDB/CasMT/Sync")      ->Threads(32);
#endif
#endif // BENCH_NO_MT

// clang-format on

} // namespace

// Publish dataset_size into the JSON context section so the CSV tracking
// script can record it as a column alongside git_commit and timestamp.
// NOLINTNEXTLINE(cert-err58-cpp)
const bool kDatasetSizeContext = [] {
  benchmark::AddCustomContext("dataset_size", std::to_string(kDatasetSize));
  benchmark::AddCustomContext("pool_bytes", std::to_string(kPoolCapacityBytes));
  benchmark::AddCustomContext("max_file_bytes", std::to_string(kMaxFileBytes));
  return true;
}();

BENCHMARK_MAIN();

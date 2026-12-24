// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2026 Gustavo Amigo
//
// bytecaskdb_plugin.cc — MariaDB plugin registration for ByteCaskDB.
//
// Implements the handlerton lifecycle:
//   bytecaskdb_init()   — opens the global DB, rebuilds catalog cache.
//   bytecaskdb_deinit() — closes the global DB.
//
// Persistent catalog: table metadata and ID counters are stored inside
// ByteCaskDB under the 0x01 namespace.  An in-memory cache (name → id,
// id → meta) is rebuilt at startup by scanning the catalog key range.

#include "my_global.h"
#include "handler.h"
#include "mysql/plugin.h"
#include "mysqld_error.h"
#include "log.h"

#include "ha_bytecaskdb.h"
#include "catalog.h"
#include "bytecaskdb_txn.h"
#include "bytecask_view.h"
#include "degraded.h"
#include "key_encoding.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>

namespace bytecaskdb {
// Live values of the dynamic system variables. MariaDB writes a sysvar's
// backing store from the SET GLOBAL thread; readers on query and vacuum
// threads never touch that store directly. Instead each dynamic sysvar has an
// update callback that publishes into one of these atomics, so a concurrent
// read is a relaxed load rather than a data race. Defined outside the
// !PLUGIN_TESTING guard so the accessors below link in test builds too.
std::atomic<std::size_t> g_bulk_copy_flush_bytes{64ULL * 1024 * 1024};
std::atomic<bool>        g_verify_checksums{true};
std::atomic<double>      g_vacuum_fragmentation_threshold{0.5};
std::atomic<unsigned long> g_vacuum_busy_interval_ms{500};
std::atomic<unsigned long> g_vacuum_idle_interval_ms{30000};
std::atomic<unsigned long> g_sync_mode{kSyncAtEveryCommit};
std::atomic<unsigned long> g_sync_interval_ms{1000};
}  // namespace bytecaskdb

#ifndef PLUGIN_TESTING
// ---------------------------------------------------------------------------
// System variables (global scope — MariaDB plugin API requirement)
// ---------------------------------------------------------------------------

// Order must match bytecask::IoBackend.
static const char *io_backend_names[] = {"pread", "mmap", "buffer_pool",
                                         NullS};
static TYPELIB io_backend_typelib = {
    array_elements(io_backend_names) - 1, "io_backend_typelib",
    io_backend_names, nullptr};

static unsigned long sysvar_io_backend = 0;  // pread
static MYSQL_SYSVAR_ENUM(io_backend, sysvar_io_backend,
    PLUGIN_VAR_READONLY,
    "How sealed data files are read: pread (default), mmap, or buffer_pool. "
    "The active file is unaffected — it is written the same way in every mode.",
    nullptr, nullptr, 0, &io_backend_typelib);

static unsigned long long sysvar_buffer_pool_size = 0;
static MYSQL_SYSVAR_ULONGLONG(buffer_pool_size, sysvar_buffer_pool_size,
    PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
    "Buffer pool size in bytes, used only when bytecaskdb_io_backend is "
    "buffer_pool. TOTAL footprint, not just frame bytes. Must be at least "
    "2 x bytecaskdb_max_file_bytes.",
    nullptr, nullptr, 0, 0, ~0ULL, 1);

static my_bool sysvar_buffer_pool_direct_io = TRUE;
static MYSQL_SYSVAR_BOOL(buffer_pool_direct_io, sysvar_buffer_pool_direct_io,
    PLUGIN_VAR_READONLY,
    "Fill the buffer pool with O_DIRECT so it is the only consumer of memory "
    "for sealed-file data (default ON). Filesystems that refuse it fall back "
    "to buffered fills per file.",
    nullptr, nullptr, TRUE);

static unsigned long long sysvar_max_file_bytes = 64ULL * 1024 * 1024;
static MYSQL_SYSVAR_ULONGLONG(max_file_bytes, sysvar_max_file_bytes,
    PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
    "Active data file rotation threshold in bytes (default 64 MiB). "
    "Sealed files are the unit of vacuum.",
    nullptr, nullptr,
    64ULL * 1024 * 1024,          // default 64 MiB
    1ULL * 1024 * 1024,           // min 1 MiB
    4ULL * 1024 * 1024 * 1024,    // max 4 GiB (engine hard ceiling)
    0);

// Update callbacks for the dynamic sysvars: MariaDB has already validated and
// clamped *save; store it in the plain backing variable (so SHOW VARIABLES
// reads it) and publish it to the atomic the hot paths read.
template <typename Backing, typename Atomic>
static void publish_sysvar(void *var_ptr, const void *save, Atomic &live) {
  const auto v = *static_cast<const Backing *>(save);
  *static_cast<Backing *>(var_ptr) = v;
  live.store(static_cast<typename Atomic::value_type>(v),
             std::memory_order_relaxed);
}

static std::size_t sysvar_bulk_copy_flush_bytes = 64ULL * 1024 * 1024;
static void update_bulk_copy_flush_bytes(THD *, st_mysql_sys_var *,
                                         void *var_ptr, const void *save) {
  publish_sysvar<std::size_t>(var_ptr, save,
                              bytecaskdb::g_bulk_copy_flush_bytes);
}
static MYSQL_SYSVAR_SIZE_T(bulk_copy_flush_bytes, sysvar_bulk_copy_flush_bytes,
    PLUGIN_VAR_RQCMDARG,
    "Max buffered bytes before a batch flush during ALTER TABLE ... "
    "ALGORITHM=COPY (index builds). Bounds plugin memory and per-batch "
    "latency when reindexing large tables.",
    nullptr, update_bulk_copy_flush_bytes,
    64ULL * 1024 * 1024,          // default 64 MiB
    4096,                         // min 4 KiB (small values are for testing)
    4ULL * 1024 * 1024 * 1024,    // max 4 GiB
    0);

static my_bool sysvar_verify_checksums = TRUE;
static void update_verify_checksums(THD *, st_mysql_sys_var *,
                                    void *var_ptr, const void *save) {
  publish_sysvar<my_bool>(var_ptr, save, bytecaskdb::g_verify_checksums);
}
static MYSQL_SYSVAR_BOOL(verify_checksums, sysvar_verify_checksums,
    PLUGIN_VAR_RQCMDARG,
    "CRC-verify every value read from disk (default ON)",
    nullptr, update_verify_checksums, TRUE);

// Order must match the kSync* constants in ha_bytecaskdb.h.
static const char *sync_mode_names[] = {"AT_EVERY_COMMIT", "AT_INTERVAL",
                                        "AT_FILE_ROTATION", NullS};
static TYPELIB sync_mode_typelib = {
    array_elements(sync_mode_names) - 1, "sync_mode_typelib",
    sync_mode_names, nullptr};

namespace bytecaskdb {
static void wake_sync_flusher();  // defined with the flusher thread below
}  // namespace bytecaskdb

static unsigned long sysvar_sync = bytecaskdb::kSyncAtEveryCommit;
static void update_sync(THD *, st_mysql_sys_var *, void *var_ptr,
                        const void *save) {
  publish_sysvar<unsigned long>(var_ptr, save, bytecaskdb::g_sync_mode);
  bytecaskdb::wake_sync_flusher();
}
static MYSQL_SYSVAR_ENUM(sync, sysvar_sync,
    PLUGIN_VAR_RQCMDARG,
    "When committed transactions reach disk. AT_EVERY_COMMIT (default): "
    "fdatasync before COMMIT returns. AT_INTERVAL: written at COMMIT, synced "
    "every bytecaskdb_sync_interval_ms; an OS crash loses at most one "
    "interval. AT_FILE_ROTATION: synced only when the active data file "
    "rotates and at shutdown; an OS crash loses up to one data file. A "
    "mariadbd crash loses nothing in any mode, and DDL is always synced.",
    nullptr, update_sync, bytecaskdb::kSyncAtEveryCommit, &sync_mode_typelib);

static unsigned long sysvar_sync_interval_ms = 1000;
static void update_sync_interval_ms(THD *, st_mysql_sys_var *, void *var_ptr,
                                    const void *save) {
  publish_sysvar<unsigned long>(var_ptr, save, bytecaskdb::g_sync_interval_ms);
  bytecaskdb::wake_sync_flusher();
}
static MYSQL_SYSVAR_ULONG(sync_interval_ms, sysvar_sync_interval_ms,
    PLUGIN_VAR_RQCMDARG,
    "With bytecaskdb_sync = AT_INTERVAL, how often committed transactions are "
    "synced to disk, in milliseconds (default 1000)",
    nullptr, update_sync_interval_ms,
    1000, 1, 60000, 0);

static double sysvar_vacuum_fragmentation_threshold = 0.5;
static void update_vacuum_fragmentation_threshold(THD *, st_mysql_sys_var *,
                                                  void *var_ptr,
                                                  const void *save) {
  publish_sysvar<double>(var_ptr, save,
                         bytecaskdb::g_vacuum_fragmentation_threshold);
}
static MYSQL_SYSVAR_DOUBLE(vacuum_fragmentation_threshold,
    sysvar_vacuum_fragmentation_threshold,
    PLUGIN_VAR_RQCMDARG,
    "Minimum fraction of dead bytes [0.0, 1.0] a sealed file must have "
    "before background vacuum rewrites it (default 0.5)",
    nullptr, update_vacuum_fragmentation_threshold,
    0.5, 0.0, 1.0, 0);

static unsigned long sysvar_vacuum_busy_interval_ms = 500;
static void update_vacuum_busy_interval_ms(THD *, st_mysql_sys_var *,
                                           void *var_ptr, const void *save) {
  publish_sysvar<unsigned long>(var_ptr, save,
                                bytecaskdb::g_vacuum_busy_interval_ms);
}
static MYSQL_SYSVAR_ULONG(vacuum_busy_interval_ms,
    sysvar_vacuum_busy_interval_ms,
    PLUGIN_VAR_RQCMDARG,
    "Pause between background vacuum passes while files are being "
    "reclaimed, in milliseconds (default 500)",
    nullptr, update_vacuum_busy_interval_ms,
    500, 10, 3600UL * 1000, 0);

static unsigned long sysvar_vacuum_idle_interval_ms = 30000;
static void update_vacuum_idle_interval_ms(THD *, st_mysql_sys_var *,
                                           void *var_ptr, const void *save) {
  publish_sysvar<unsigned long>(var_ptr, save,
                                bytecaskdb::g_vacuum_idle_interval_ms);
}
static MYSQL_SYSVAR_ULONG(vacuum_idle_interval_ms,
    sysvar_vacuum_idle_interval_ms,
    PLUGIN_VAR_RQCMDARG,
    "Pause between background vacuum passes when the last pass found "
    "nothing to reclaim, in milliseconds (default 30000)",
    nullptr, update_vacuum_idle_interval_ms,
    30000, 100, 86400UL * 1000, 0);

// A value from the option file or command line is written straight into the
// backing variable before the plugin initialises; only SET GLOBAL runs the
// update callbacks. Without this the atomics would keep their compiled-in
// defaults while SHOW VARIABLES reported the configured value.
static void publish_startup_sysvars() {
  bytecaskdb::g_bulk_copy_flush_bytes.store(sysvar_bulk_copy_flush_bytes,
                                            std::memory_order_relaxed);
  bytecaskdb::g_verify_checksums.store(sysvar_verify_checksums,
                                       std::memory_order_relaxed);
  bytecaskdb::g_vacuum_fragmentation_threshold.store(
      sysvar_vacuum_fragmentation_threshold, std::memory_order_relaxed);
  bytecaskdb::g_vacuum_busy_interval_ms.store(sysvar_vacuum_busy_interval_ms,
                                              std::memory_order_relaxed);
  bytecaskdb::g_vacuum_idle_interval_ms.store(sysvar_vacuum_idle_interval_ms,
                                              std::memory_order_relaxed);
  bytecaskdb::g_sync_mode.store(sysvar_sync, std::memory_order_relaxed);
  bytecaskdb::g_sync_interval_ms.store(sysvar_sync_interval_ms,
                                       std::memory_order_relaxed);
}

static struct st_mysql_sys_var *bytecaskdb_system_variables[] = {
    MYSQL_SYSVAR(io_backend),
    MYSQL_SYSVAR(buffer_pool_size),
    MYSQL_SYSVAR(buffer_pool_direct_io),
    MYSQL_SYSVAR(max_file_bytes),
    MYSQL_SYSVAR(bulk_copy_flush_bytes),
    MYSQL_SYSVAR(verify_checksums),
    MYSQL_SYSVAR(sync),
    MYSQL_SYSVAR(sync_interval_ms),
    MYSQL_SYSVAR(vacuum_fragmentation_threshold),
    MYSQL_SYSVAR(vacuum_busy_interval_ms),
    MYSQL_SYSVAR(vacuum_idle_interval_ms),
    nullptr,
};
#endif // !PLUGIN_TESTING

namespace bytecaskdb {

// Holder for the engine instance. `bytecask::DB` is non-copyable AND
// non-moveable (relies on mandatory copy elision in `DB::open`), so it cannot
// live inside `std::unique_ptr` or `std::optional` directly. Wrapping it in a
// struct whose constructor performs the open allows us to manage its lifetime
// through `std::unique_ptr<DBHolder>` instead.
struct DBHolder {
  bytecask::DB db;
  DBHolder(const std::string &dir, bytecask::Options opts)
      : db{bytecask::DB::open(dir, std::move(opts))} {}
};

// Definitions for the globals declared extern in ha_bytecaskdb.h.
std::unique_ptr<DBHolder>      g_db_owner;
bytecask::DB                  *g_db           = nullptr;
handlerton                    *bytecaskdb_hton = nullptr;

std::size_t catalog_bulk_copy_flush_bytes() {
  std::size_t v = g_bulk_copy_flush_bytes.load(std::memory_order_relaxed);
  return v ? v : (64ULL * 1024 * 1024);
}

bool plugin_sync_at_commit() {
  return g_sync_mode.load(std::memory_order_relaxed) == kSyncAtEveryCommit;
}

bytecask::ReadOptions plugin_read_options() {
  return bytecask::ReadOptions{
      .verify_checksums = g_verify_checksums.load(std::memory_order_relaxed)};
}

// ---------------------------------------------------------------------------
// Persistent catalog — in-memory caches rebuilt at startup.
// ---------------------------------------------------------------------------

static std::mutex                          s_catalog_mu;
static std::map<std::string, uint32_t>     s_name_to_id;
static std::map<uint32_t, TableMeta>       s_id_to_meta;

// Per-table synthetic rowid counters for tables without a PRIMARY KEY.
// Map insertion is guarded by s_rowid_counters_mu; reads/fetch_add on an
// existing entry are lock-free via std::atomic.
static std::mutex                                       s_rowid_counters_mu;
static std::map<uint32_t, std::unique_ptr<std::atomic<uint64_t>>>
                                                        s_rowid_counters;

static std::atomic<uint64_t> &rowid_counter_for(uint32_t table_id) {
  std::lock_guard<std::mutex> lk{s_rowid_counters_mu};
  auto it = s_rowid_counters.find(table_id);
  if (it == s_rowid_counters.end()) {
    auto [ins, _] = s_rowid_counters.emplace(
        table_id, std::make_unique<std::atomic<uint64_t>>(0));
    it = ins;
  }
  return *it->second;
}

uint64_t catalog_alloc_rowid(uint32_t table_id) {
  return rowid_counter_for(table_id).fetch_add(1) + 1;
}

// Atomically reserves `count` consecutive values. Returns the first value.
uint64_t catalog_alloc_rowid_range(uint32_t table_id, uint64_t count) {
  if (count == 0) { count = 1; }
  return rowid_counter_for(table_id).fetch_add(count) + 1;
}

uint64_t catalog_peek_rowid(uint32_t table_id) {
  return rowid_counter_for(table_id).load();
}

void catalog_seed_rowid(uint32_t table_id, uint64_t high_water) {
  auto &c = rowid_counter_for(table_id);
  // Only raise the counter; never lower it.
  uint64_t expected = c.load();
  while (high_water > expected &&
         !c.compare_exchange_weak(expected, high_water)) {
    // expected updated by CAS failure; loop.
  }
}

void catalog_drop_rowid(uint32_t table_id) {
  std::lock_guard<std::mutex> lk{s_rowid_counters_mu};
  s_rowid_counters.erase(table_id);
}

// Unconditionally sets the counter to `value` — for TRUNCATE / explicit reset.
void catalog_reset_rowid(uint32_t table_id, uint64_t value) {
  rowid_counter_for(table_id).store(value);
}

// ---------------------------------------------------------------------------
// Per-table AUTO_INCREMENT counters — independent of synthetic rowid counters.
// ---------------------------------------------------------------------------

static std::mutex                                       s_autoinc_counters_mu;
static std::map<uint32_t, std::unique_ptr<std::atomic<uint64_t>>>
                                                        s_autoinc_counters;

static std::atomic<uint64_t> &autoinc_counter_for(uint32_t table_id) {
  std::lock_guard<std::mutex> lk{s_autoinc_counters_mu};
  auto it = s_autoinc_counters.find(table_id);
  if (it == s_autoinc_counters.end()) {
    auto [ins, _] = s_autoinc_counters.emplace(
        table_id, std::make_unique<std::atomic<uint64_t>>(0));
    it = ins;
  }
  return *it->second;
}

uint64_t catalog_alloc_autoinc_range(uint32_t table_id, uint64_t count) {
  if (count == 0) { count = 1; }
  return autoinc_counter_for(table_id).fetch_add(count) + 1;
}

uint64_t catalog_peek_autoinc(uint32_t table_id) {
  return autoinc_counter_for(table_id).load();
}

std::atomic<uint64_t> *catalog_autoinc_ptr(uint32_t table_id) {
  return &autoinc_counter_for(table_id);
}

void catalog_seed_autoinc(uint32_t table_id, uint64_t high_water) {
  auto &c = autoinc_counter_for(table_id);
  uint64_t expected = c.load();
  while (high_water > expected &&
         !c.compare_exchange_weak(expected, high_water)) {
  }
}

void catalog_reset_autoinc(uint32_t table_id, uint64_t value) {
  autoinc_counter_for(table_id).store(value);
}

void catalog_drop_autoinc(uint32_t table_id) {
  std::lock_guard<std::mutex> lk{s_autoinc_counters_mu};
  s_autoinc_counters.erase(table_id);
}

// ---------------------------------------------------------------------------
// Per-table row count counters — seeded at startup, maintained by handler.
// ---------------------------------------------------------------------------

static std::mutex                                       s_row_count_mu;
static std::map<uint32_t, std::unique_ptr<std::atomic<int64_t>>>
                                                        s_row_counts;

static std::atomic<int64_t> &row_count_for(uint32_t table_id) {
  std::lock_guard<std::mutex> lk{s_row_count_mu};
  auto it = s_row_counts.find(table_id);
  if (it == s_row_counts.end()) {
    auto [ins, _] = s_row_counts.emplace(
        table_id, std::make_unique<std::atomic<int64_t>>(0));
    it = ins;
  }
  return *it->second;
}

int64_t catalog_row_count(uint32_t table_id) {
  return row_count_for(table_id).load();
}

std::atomic<int64_t> *catalog_row_count_ptr(uint32_t table_id) {
  return &row_count_for(table_id);
}

// Does nothing for a table that has no counter: it was dropped.
void catalog_row_count_add(uint32_t table_id, int64_t delta) {
  std::lock_guard<std::mutex> lk{s_row_count_mu};
  if (const auto it = s_row_counts.find(table_id); it != s_row_counts.end()) {
    it->second->fetch_add(delta);
  }
}

void catalog_row_count_reset(uint32_t table_id) {
  row_count_for(table_id).store(0);
}

void catalog_drop_row_count(uint32_t table_id) {
  std::lock_guard<std::mutex> lk{s_row_count_mu};
  s_row_counts.erase(table_id);
}

// A TableMeta::full_name ("db\0table\0") as "db/table", for a log message.
static std::string printable_table_name(std::string name) {
  if (!name.empty() && name.back() == '\0') { name.pop_back(); }
  std::ranges::replace(name, '\0', '/');
  return name;
}

// Rebuilds the in-memory caches by scanning the catalog key range. Called
// once during plugin init, which fails when this returns false: the scan
// failed, or an entry cannot be decoded. A table left out of the caches would
// read as absent, so DROP would report success and leave its rows, and CREATE
// would write over its entry.
bool catalog_init(bytecask::DB *db) {
  auto [lower, upper] = table_meta_scan_bounds();
  bool all_decoded = true;
  try {
    for (auto &entry : db->iter_from({}, as_view(lower.data(), lower.size()))) {
      // Stop if past the upper bound.
      const auto *kp = u8_data(entry.key);
      if (entry.key.size() < upper.size() ||
          std::memcmp(kp, upper.data(), upper.size()) >= 0) {
        break;
      }

      TableMeta meta;
      if (deserialize_table_meta(u8_data(entry.value), entry.value.size(), meta)) {
        s_name_to_id.emplace(meta.full_name, meta.table_id);
        s_id_to_meta.emplace(meta.table_id, std::move(meta));
      } else {
        // The key holds the name whatever the value does. The scan goes on,
        // so one start names every such table.
        const std::string name(kp + lower.size(), kp + entry.key.size());
        sql_print_error("ByteCaskDB: the catalog entry of table %s cannot be "
                        "decoded; a newer version may have written it",
                        printable_table_name(name).c_str());
        all_decoded = false;
      }
    }
  } catch (const std::exception &e) {
    sql_print_error("ByteCaskDB: catalog scan failed: %s", e.what());
    return false;
  }
  if (!all_decoded) { return false; }

  sql_print_information("ByteCaskDB: catalog loaded: %zu tables",
          s_name_to_id.size());

  // Seed per-table row counts by scanning the row namespace for each table.
  for (auto &[tid, meta] : s_id_to_meta) {
    auto lo = table_id_prefix(tid);
    auto hi = table_id_upper_bound(tid);
    int64_t count = 0;
    try {
      for (auto &k : db->keys_from({}, as_view(lo.data(), lo.size()))) {
        if (k.size() < hi.size() ||
            std::memcmp(u8_data(k), hi.data(), hi.size()) >= 0) {
          break;
        }
        ++count;
      }
    } catch (const std::exception &e) {
      // The count only feeds the optimizer, so the server starts with the
      // rows counted so far.
      sql_print_error("ByteCaskDB: counting the rows of table %s failed after "
                      "%lld; its row estimate is low until a restart: %s",
                      printable_table_name(meta.full_name).c_str(),
                      static_cast<long long>(count), e.what());
    }
    row_count_for(tid).store(count);
  }

  return true;
}

// Allocates a new table_id atomically using a snapshot + write plan with
// auto-conflict detection on the counter key. Retries on conflict.
uint32_t catalog_alloc_table_id(bytecask::DB *db) {
  auto ckey = counter_key(kCounterTableId);

  for (;;) {
    bytecask::Snapshot snap = db->snapshot();

    bytecask::Bytes val;
    uint64_t current_id = 0;
    try {
      if (snap.get({}, as_view(ckey.data(), ckey.size()), val)) {
        if (val.size() != 8) {
          sql_print_error("ByteCaskDB: the table id counter holds %zu bytes, "
                          "not 8", val.size());
          return 0;
        }
        current_id = decode_counter_value(u8_data(val), val.size());
      }
    } catch (const std::exception &e) {
      sql_print_error("ByteCaskDB: alloc_table_id read failed: %s",
              e.what());
      return 0;
    }

    uint64_t new_id = current_id + 1;
    auto new_val = encode_counter_value(new_id);

    bytecask::WritePlan plan{std::move(snap)};
    plan.put(as_view(ckey.data(), ckey.size()),
             as_view(new_val.data(), new_val.size()));

    bool committed = false;
    try {
      committed = db->apply_batch(bytecask::WriteOptions{.sync = true},
                                  std::move(plan)).has_value();
    } catch (const std::exception &e) {
      abort_if_degraded(*db, "alloc_table_id");
      sql_print_error("ByteCaskDB: alloc_table_id apply failed: %s",
              e.what());
      return 0;
    }

    if (committed) {
      return static_cast<uint32_t>(new_id);
    }
    // conflict: retry
  }
}

// Persists table metadata and updates in-memory caches.
bool catalog_put_table_meta(bytecask::DB *db, const TableMeta &meta,
                            const char *name) {
  auto normalized = normalize_table_name(name);
  auto key = table_meta_key(name);
  auto val = serialize_table_meta(meta);
  // An entry the next start cannot decode would keep the plugin from loading.
  if (val.empty()) {
    sql_print_error("ByteCaskDB: the metadata of table %s cannot be encoded",
                    name);
    return false;
  }

  try {
    db->put(bytecask::WriteOptions{.sync = true},
            as_view(key.data(), key.size()),
            as_view(val.data(), val.size()));
  } catch (const std::exception &e) {
    abort_if_degraded(*db, "put_table_meta");
    sql_print_error("ByteCaskDB: put_table_meta failed: %s", e.what());
    return false;
  }

  std::lock_guard<std::mutex> lk{s_catalog_mu};
  s_name_to_id[normalized] = meta.table_id;
  s_id_to_meta[meta.table_id] = meta;
  return true;
}

// Deletes table metadata and updates in-memory caches.
bool catalog_delete_table_meta(bytecask::DB *db, const char *name) {
  auto normalized = normalize_table_name(name);
  auto key = table_meta_key(name);

  try {
    (void)db->del(bytecask::WriteOptions{.sync = true},
                  as_view(key.data(), key.size()));
  } catch (const std::exception &e) {
    abort_if_degraded(*db, "delete_table_meta");
    sql_print_error("ByteCaskDB: delete_table_meta failed: %s",
            e.what());
    return false;
  }

  std::lock_guard<std::mutex> lk{s_catalog_mu};
  auto it = s_name_to_id.find(normalized);
  if (it != s_name_to_id.end()) {
    catalog_drop_rowid(it->second);
    catalog_drop_autoinc(it->second);
    catalog_drop_row_count(it->second);
    s_id_to_meta.erase(it->second);
    s_name_to_id.erase(it);
  }
  return true;
}

// Evicts a table from the in-memory catalog cache without touching the DB.
// Used when the catalog key is already deleted as part of an atomic WritePlan.
void catalog_evict_from_cache(const char *name) {
  auto normalized = normalize_table_name(name);
  std::lock_guard<std::mutex> lk{s_catalog_mu};
  auto it = s_name_to_id.find(normalized);
  if (it != s_name_to_id.end()) {
    catalog_drop_rowid(it->second);
    catalog_drop_autoinc(it->second);
    catalog_drop_row_count(it->second);
    s_id_to_meta.erase(it->second);
    s_name_to_id.erase(it);
  }
}

// Atomically renames table metadata: deletes old key, inserts new key.
bool catalog_rename_table_meta(bytecask::DB *db,
                               const char *from, const char *to) {
  auto old_normalized = normalize_table_name(from);
  auto new_normalized = normalize_table_name(to);
  auto old_key = table_meta_key(from);
  auto new_key = table_meta_key(to);

  // Read existing metadata.
  bytecask::Bytes val;
  try {
    if (!db->get({}, as_view(old_key.data(), old_key.size()), val)) {
      sql_print_error("ByteCaskDB: rename of table %s failed: it is not in "
                      "the catalog", from);
      return false;
    }
  } catch (const std::exception &e) {
    sql_print_error("ByteCaskDB: rename_table_meta read failed: %s",
            e.what());
    return false;
  }

  TableMeta meta;
  if (!deserialize_table_meta(u8_data(val), val.size(), meta)) {
    sql_print_error("ByteCaskDB: rename of table %s failed: its catalog entry "
                    "cannot be decoded", from);
    return false;
  }

  meta.full_name = new_normalized;
  auto new_val = serialize_table_meta(meta);

  // Atomic: delete old + put new.
  bytecask::WritePlan plan{kPluginSizeLimits};
  plan.del(as_view(old_key.data(), old_key.size()));
  plan.put(as_view(new_key.data(), new_key.size()),
           as_view(new_val.data(), new_val.size()));

  bool committed = false;
  try {
    committed = db->apply_batch(bytecask::WriteOptions{.sync = true},
                                std::move(plan)).has_value();
  } catch (const std::exception &e) {
    abort_if_degraded(*db, "rename_table_meta");
    sql_print_error("ByteCaskDB: rename_table_meta apply failed: %s",
            e.what());
    return false;
  }
  if (!committed) {
    sql_print_error("ByteCaskDB: rename of table %s failed: the engine "
                    "reported a conflict on a plan that cannot have one", from);
    return false;
  }

  std::lock_guard<std::mutex> lk{s_catalog_mu};
  auto it = s_name_to_id.find(old_normalized);
  if (it != s_name_to_id.end()) {
    uint32_t tid = it->second;
    s_name_to_id.erase(it);
    s_name_to_id[new_normalized] = tid;
    if (auto mit = s_id_to_meta.find(tid); mit != s_id_to_meta.end()) {
      mit->second.full_name = new_normalized;
    }
  }
  return true;
}

// In-memory lookups (fast path).
std::optional<uint32_t> catalog_lookup_table_id(const char *name) {
  auto normalized = normalize_table_name(name);
  std::lock_guard<std::mutex> lk{s_catalog_mu};
  auto it = s_name_to_id.find(normalized);
  if (it != s_name_to_id.end()) {
    return it->second;
  }
  return std::nullopt;
}

bool catalog_copy_meta(uint32_t table_id, TableMeta &out) {
  std::lock_guard<std::mutex> lk{s_catalog_mu};
  auto it = s_id_to_meta.find(table_id);
  if (it == s_id_to_meta.end()) {
    return false;
  }
  out = it->second;
  return true;
}

} // namespace bytecaskdb

// ---------------------------------------------------------------------------
// A degraded engine: abort (#294, degraded.h). Outside PLUGIN_TESTING's
// exclusion, so the proof tests run the abort they check for.
// ---------------------------------------------------------------------------

void abort_if_degraded(bytecask::DB &db, const char *what) noexcept {
  if (!db.is_degraded()) return;
  std::string reason;
  try {
    reason = db.degraded_reason();
  } catch (...) {
    // Out of memory for the copy: abort without it.
  }
  sql_print_error("ByteCaskDB: %s: the engine refused writes after a write "
                  "failure (%s). Aborting; recovery runs at restart.",
                  what, reason.c_str());
  std::abort();
}

#ifndef PLUGIN_TESTING

namespace bytecaskdb {

// ---------------------------------------------------------------------------
// Handler factory — called by MariaDB for every open/create
// ---------------------------------------------------------------------------

static handler *bytecaskdb_create_handler(handlerton *hton,
                                          TABLE_SHARE *table,
                                          MEM_ROOT *mem_root) {
  return new (mem_root) ha_bytecaskdb(hton, table);
}

// ---------------------------------------------------------------------------
// Handlerton callbacks — commit / rollback / savepoints / close_connection
// ---------------------------------------------------------------------------

static int bytecaskdb_commit(handlerton *hton, THD *thd, bool all) {
  auto *txn = static_cast<MariaDBTxn *>(thd_get_ha_data(thd, hton));
  if (!txn) { return 0; }
  return txn->commit(thd, all);
}

static int bytecaskdb_rollback(handlerton *hton, THD *thd, bool all) {
  auto *txn = static_cast<MariaDBTxn *>(thd_get_ha_data(thd, hton));
  if (!txn) { return 0; }
  txn->rollback(thd, all);
  return 0;
}

static int bytecaskdb_savepoint_set(handlerton *hton, THD *thd, void *sv) {
  auto *txn = static_cast<MariaDBTxn *>(thd_get_ha_data(thd, hton));
  if (!txn) { return 0; }
  txn->savepoint_set(sv);
  return 0;
}

static int bytecaskdb_savepoint_rollback(handlerton *hton, THD *thd, void *sv) {
  auto *txn = static_cast<MariaDBTxn *>(thd_get_ha_data(thd, hton));
  if (!txn) { return 0; }
  return txn->savepoint_rollback(sv) ? 0 : HA_ERR_GENERIC;
}

static int bytecaskdb_savepoint_release(handlerton *hton, THD *thd, void *sv) {
  auto *txn = static_cast<MariaDBTxn *>(thd_get_ha_data(thd, hton));
  if (!txn) { return 0; }
  txn->savepoint_release(sv);
  return 0;
}

static int bytecaskdb_close_connection(handlerton *hton, THD *thd) {
  auto *txn = static_cast<MariaDBTxn *>(thd_get_ha_data(thd, hton));
  if (txn) {
    delete txn;
    thd_set_ha_data(thd, hton, nullptr);
  }
  return 0;
}

static int bytecaskdb_start_consistent_snapshot(handlerton *hton, THD *thd) {
  // Create a snapshot for consistent reads (needed for mysqldump --single-transaction)
  if (!g_db) { return 1; }

  auto *txn = static_cast<MariaDBTxn *>(thd_get_ha_data(thd, hton));
  if (!txn) {
    txn = new MariaDBTxn(g_db);
    thd_set_ha_data(thd, hton, txn);
  }

  // Ensure the transaction has a snapshot for consistent reads
  txn->begin_if_needed(thd, hton);
  return 0;
}

// ---------------------------------------------------------------------------
// SHOW ENGINE BYTECASKDB STATUS
// ---------------------------------------------------------------------------

static bool bytecaskdb_show_status(handlerton * /*hton*/, THD *thd,
                                   stat_print_fn *stat_print,
                                   enum ha_stat_type stat_type) {
  if (stat_type != HA_ENGINE_STATUS)
    return false;

  auto counters = g_db->stats();
  std::string output;
  for (auto &[name, value] : counters)
    output += name + ": " + std::to_string(value) + "\n";

  if (g_db->is_degraded())
    output += "degraded_reason: " + g_db->degraded_reason() + "\n";

  return stat_print(thd, "BYTECASKDB", 10, "", 0,
                    output.c_str(), output.size());
}

// ---------------------------------------------------------------------------
// Background vacuum thread
// ---------------------------------------------------------------------------

static std::thread             s_vacuum_thread;
static std::mutex              s_vacuum_mu;
static std::condition_variable s_vacuum_cv;
static bool                    s_vacuum_stop = false;

// Backup: vacuum pause state (guarded by s_vacuum_mu).
static int                                s_vacuum_pause_count = 0;
static bool                               s_vacuum_in_progress = false;
static std::condition_variable            s_vacuum_idle_cv;
static std::optional<bytecask::FileManifest> s_backup_manifest;

// The vacuum sysvars are re-read on every pass, so a SET GLOBAL takes effect
// after at most one pause of the previous length.
static void vacuum_loop() {
  std::unique_lock<std::mutex> lk{s_vacuum_mu};
  while (!s_vacuum_stop) {
    bool more_work = false;
    if (g_db && s_vacuum_pause_count == 0) {
      s_vacuum_in_progress = true;
      lk.unlock();
      try {
        more_work = g_db->vacuum(bytecask::VacuumOptions{
            .fragmentation_threshold = g_vacuum_fragmentation_threshold.load(
                std::memory_order_relaxed)});
      } catch (const std::exception &e) {
        // A vacuum that fails cleans up its own copy and leaves the engine
        // writable; one that degraded it is a write failure like any other.
        abort_if_degraded(*g_db, "vacuum");
        sql_print_error("ByteCaskDB: vacuum error: %s", e.what());
      }
      lk.lock();
      s_vacuum_in_progress = false;
      s_vacuum_idle_cv.notify_all();
    }
    const auto &interval = more_work ? g_vacuum_busy_interval_ms
                                     : g_vacuum_idle_interval_ms;
    s_vacuum_cv.wait_for(
        lk, std::chrono::milliseconds{interval.load(std::memory_order_relaxed)},
        [] { return s_vacuum_stop; });
  }
}

// ---------------------------------------------------------------------------
// Background sync flusher
// ---------------------------------------------------------------------------
//
// Its own thread, not the vacuum thread: a long vacuum pass must not delay
// the sync that bounds what an OS crash can lose. It ticks in every mode but
// AT_FILE_ROTATION. Under AT_EVERY_COMMIT every commit is already synced and
// a sync-only write costs no fdatasync; the tick is there for commits made
// before a switch to AT_EVERY_COMMIT, which would otherwise wait for the next
// commit to reach disk.

static std::thread             s_sync_thread;
static std::mutex              s_sync_mu;
static std::condition_variable s_sync_cv;
static bool                    s_sync_stop = false;
static bool                    s_sync_woken = false;

// SET GLOBAL of bytecaskdb_sync or bytecaskdb_sync_interval_ms: re-read both
// now rather than after the pause already in progress.
static void wake_sync_flusher() {
  {
    std::lock_guard<std::mutex> lk{s_sync_mu};
    s_sync_woken = true;
  }
  s_sync_cv.notify_one();
}

static void sync_loop() {
  std::unique_lock<std::mutex> lk{s_sync_mu};
  bool failing = false;  // log a failure once, not once per interval
  while (!s_sync_stop) {
    if (g_db &&
        g_sync_mode.load(std::memory_order_relaxed) != kSyncAtFileRotation) {
      lk.unlock();
      try {
        // An empty synced plan returns once every earlier write is durable.
        (void)g_db->apply_batch(bytecask::WriteOptions{.sync = true},
                                bytecask::WritePlan{});
        failing = false;
      } catch (const std::exception &e) {
        abort_if_degraded(*g_db, "background sync");
        if (!failing) {
          sql_print_error("ByteCaskDB: background sync failed: %s", e.what());
        }
        failing = true;
      }
      lk.lock();
    }
    s_sync_cv.wait_for(
        lk,
        std::chrono::milliseconds{
            g_sync_interval_ms.load(std::memory_order_relaxed)},
        [] { return s_sync_stop || s_sync_woken; });
    s_sync_woken = false;
  }
}

// ---------------------------------------------------------------------------
// Backup: manifest file helpers
// ---------------------------------------------------------------------------

static constexpr const char *kBackupManifestName = "backup_manifest.txt";

// Throws unless every line reached the file: a backup that follows a short
// list is missing data.
static void write_backup_manifest(const std::string &db_path,
                                  const bytecask::FileManifest &manifest) {
  auto path = std::filesystem::path{db_path} / kBackupManifestName;
  std::ofstream out{path, std::ios::trunc};
  out << "# ByteCaskDB backup manifest\n";
  out << "# through_sequence: " << manifest.through_sequence << "\n";
  for (const auto &f : manifest.files) {
    out << f.data_path.filename().string() << "\n";
    out << f.hint_path.filename().string() << "\n";
  }
  out.close();
  if (!out) {
    throw std::runtime_error("could not write " + path.string());
  }
}

// A manifest left behind makes the next start stop (apply_backup_manifest),
// so a failure is logged.
static void remove_backup_manifest(const std::string &db_path) {
  const auto path = std::filesystem::path{db_path} / kBackupManifestName;
  std::error_code ec;
  std::filesystem::remove(path, ec);
  if (ec) {
    sql_print_error("ByteCaskDB: could not remove '%s': %s. Remove it before "
                    "the next restart.", path.c_str(), ec.message().c_str());
  }
}

// Called during bytecaskdb_init before DB::open(). A backup_manifest.txt means
// this directory was restored from a backup, or the server died during one.
// Deletes the manifest and returns true if the directory holds exactly the
// data files it lists. Returns false, changing nothing, if not:
//   - a file it does not list may hold writes committed after the backup
//     started, or be surplus that a restore copied. Nothing here tells which.
//   - a listed data file that is missing is lost data. A hint may be missing:
//     the engine rebuilds it.
static bool apply_backup_manifest(const std::string &db_path) {
  const auto manifest_path =
      std::filesystem::path{db_path} / kBackupManifestName;
  if (!std::filesystem::exists(manifest_path)) { return true; }

  std::set<std::string> listed;
  {
    std::ifstream in{manifest_path};
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#') { continue; }
      listed.insert(line);
    }
    if (!in.eof()) {
      sql_print_error("ByteCaskDB: could not read '%s'", manifest_path.c_str());
      return false;
    }
  }

  bool matches = true;
  for (const auto &entry : std::filesystem::directory_iterator{db_path}) {
    const auto ext = entry.path().extension();
    if (!entry.is_regular_file() || (ext != ".data" && ext != ".hint")) {
      continue;
    }
    const auto name = entry.path().filename().string();
    if (listed.contains(name)) { continue; }
    sql_print_error("ByteCaskDB: '%s' is not listed in %s", name.c_str(),
                    kBackupManifestName);
    matches = false;
  }
  if (!matches) {
    sql_print_error(
        "ByteCaskDB: refusing to open '%s'. If the server stopped during a "
        "backup, delete %s: every file belongs to the database. If this is a "
        "restored backup, move the files named above out of the directory.",
        db_path.c_str(), kBackupManifestName);
  }
  for (const auto &name : listed) {
    if (!name.ends_with(".data") ||
        std::filesystem::exists(std::filesystem::path{db_path} / name)) {
      continue;
    }
    sql_print_error("ByteCaskDB: refusing to open '%s': '%s' is listed in %s "
                    "and missing", db_path.c_str(), name.c_str(),
                    kBackupManifestName);
    matches = false;
  }
  if (!matches) { return false; }

  std::filesystem::remove(manifest_path);
  sql_print_information("ByteCaskDB: backup manifest applied, %zu files listed",
                        listed.size());
  return true;
}

// ---------------------------------------------------------------------------
// Backup: handlerton callbacks
// ---------------------------------------------------------------------------

static void bytecaskdb_prepare_for_backup() {
  if (!g_db) return;

  std::unique_lock<std::mutex> lk{s_vacuum_mu};
  s_vacuum_pause_count++;
  s_vacuum_idle_cv.wait(lk, [] { return !s_vacuum_in_progress; });

  lk.unlock();
  const std::string db_path = std::string(mysql_real_data_home) + "bytecaskdb";
  std::optional<bytecask::FileManifest> manifest;
  try {
    // create_manifest rotates the active file, a write like any other.
    manifest.emplace(g_db->create_manifest());
    write_backup_manifest(db_path, *manifest);
  } catch (const std::exception &e) {
    abort_if_degraded(*g_db, "backup");
    // This callback returns nothing: the error set here is what the client
    // sees. The server keeps the session in the backup stage all the same.
    sql_print_error("ByteCaskDB: backup failed: %s", e.what());
    my_printf_error(ER_UNKNOWN_ERROR,
                    "ByteCaskDB: backup failed: %s. Run BACKUP STAGE END",
                    MYF(0), e.what());
    remove_backup_manifest(db_path);
    // Nothing is being copied, and a full disk needs vacuum.
    lk.lock();
    --s_vacuum_pause_count;
    s_vacuum_cv.notify_one();
    return;
  }
  lk.lock();
  s_backup_manifest = std::move(manifest);

  sql_print_information("ByteCaskDB: backup started — vacuum paused, "
                        "%zu files sealed, through_sequence=%" PRIu64,
                        s_backup_manifest->files.size(),
                        s_backup_manifest->through_sequence);
}

static void bytecaskdb_end_backup() {
  std::string db_path = std::string(mysql_real_data_home) + "bytecaskdb";

  std::lock_guard<std::mutex> lk{s_vacuum_mu};
  s_backup_manifest.reset();
  remove_backup_manifest(db_path);
  if (s_vacuum_pause_count > 0)
    s_vacuum_pause_count--;
  s_vacuum_cv.notify_one();

  sql_print_information("ByteCaskDB: backup ended — vacuum resumed");
}

// ---------------------------------------------------------------------------
// Plugin init / deinit
// ---------------------------------------------------------------------------

static int bytecaskdb_init(void *p) {
  auto *hton = static_cast<handlerton *>(p);
  bytecaskdb_hton = hton;
  publish_startup_sysvars();

  hton->create                   = bytecaskdb_create_handler;
  hton->commit                   = bytecaskdb_commit;
  hton->rollback                 = bytecaskdb_rollback;
  hton->close_connection         = bytecaskdb_close_connection;
  hton->start_consistent_snapshot = bytecaskdb_start_consistent_snapshot;
  hton->show_status              = bytecaskdb_show_status;
  // No HTON_SUPPORTS_FOREIGN_KEYS: FOREIGN KEY clauses are recorded in the
  // catalog for DDL round-trips but nothing is enforced (see README).
  hton->flags                    = 0;
  hton->savepoint_offset         = sizeof(uint32_t);
  hton->savepoint_set            = bytecaskdb_savepoint_set;
  hton->savepoint_rollback       = bytecaskdb_savepoint_rollback;
  hton->savepoint_release        = bytecaskdb_savepoint_release;
  hton->prepare_for_backup       = bytecaskdb_prepare_for_backup;
  hton->end_backup               = bytecaskdb_end_backup;

  // Open the global database inside MariaDB's data directory.
  std::string db_path = std::string(mysql_real_data_home) + "bytecaskdb";

  try {
    if (!apply_backup_manifest(db_path)) { return 1; }
  } catch (const std::exception &e) {
    sql_print_error("ByteCaskDB: could not apply %s: %s", kBackupManifestName,
                    e.what());
    return 1;
  }

  bytecask::Options opts;
  opts.recovery_threads = 4;
  // Collation weights take up to 16 bytes a character per level: a
  // secondary entry with its PK suffix can reach the hard ceiling, and
  // create() refuses a table whose keys would pass it.
  static_assert(kPluginSizeLimits.max_key_bytes == kMaxStoredKeyBytes);
  opts.max_key_bytes = kPluginSizeLimits.max_key_bytes;
  opts.max_value_bytes = kPluginSizeLimits.max_value_bytes;
  opts.io_backend = static_cast<bytecask::IoBackend>(sysvar_io_backend);
  opts.buffer_pool.capacity_bytes =
      static_cast<std::size_t>(sysvar_buffer_pool_size);
  opts.buffer_pool.direct_io = sysvar_buffer_pool_direct_io;
  opts.max_file_bytes = sysvar_max_file_bytes;

  try {
    g_db_owner = std::make_unique<DBHolder>(db_path, opts);
    g_db = &g_db_owner->db;
  } catch (const std::exception &e) {
    sql_print_error("ByteCaskDB: failed to open global DB at '%s': %s",
            db_path.c_str(), e.what());
    return 1;
  }

  if (!catalog_init(g_db)) {
    sql_print_error("ByteCaskDB: failed to initialize catalog");
    g_db = nullptr;
    g_db_owner.reset();
    return 1;
  }

  sql_print_information("ByteCaskDB: opened global DB at '%s'",
          db_path.c_str());
  sql_print_information(
          "ByteCaskDB: io_backend=%s max_file_bytes=%llu buffer_pool_size=%llu",
          io_backend_names[sysvar_io_backend], sysvar_max_file_bytes,
          sysvar_buffer_pool_size);

  s_vacuum_stop = false;
  s_vacuum_pause_count = 0;
  s_vacuum_in_progress = false;
  s_backup_manifest.reset();
  s_vacuum_thread = std::thread{vacuum_loop};

  s_sync_stop = false;
  s_sync_woken = false;
  s_sync_thread = std::thread{sync_loop};

  return 0;
}

static int bytecaskdb_deinit(void * /*p*/) {
  {
    std::lock_guard<std::mutex> lk{s_vacuum_mu};
    s_vacuum_stop = true;
  }
  s_vacuum_cv.notify_one();
  if (s_vacuum_thread.joinable())
    s_vacuum_thread.join();

  {
    std::lock_guard<std::mutex> lk{s_sync_mu};
    s_sync_stop = true;
  }
  s_sync_cv.notify_one();
  if (s_sync_thread.joinable())
    s_sync_thread.join();

  // Close explicitly so a shutdown that lost acknowledged writes, or could
  // not write its hints, is logged; ~DB() would swallow it.
  int rc = 0;
  if (g_db_owner) {
    try {
      g_db_owner->db.close();
    } catch (const std::exception &e) {
      sql_print_error("ByteCaskDB: close failed: %s", e.what());
      rc = 1;
    }
  }
  g_db = nullptr;
  g_db_owner.reset();
  // Clear caches.
  {
    std::lock_guard<std::mutex> lk{s_catalog_mu};
    s_name_to_id.clear();
    s_id_to_meta.clear();
  }
  {
    std::lock_guard<std::mutex> lk{s_rowid_counters_mu};
    s_rowid_counters.clear();
  }
  {
    std::lock_guard<std::mutex> lk{s_autoinc_counters_mu};
    s_autoinc_counters.clear();
  }
  {
    std::lock_guard<std::mutex> lk{s_row_count_mu};
    s_row_counts.clear();
  }
  return rc;
}

} // namespace bytecaskdb

// ---------------------------------------------------------------------------
// MariaDB / MySQL plugin descriptor
// ---------------------------------------------------------------------------

struct st_mysql_storage_engine bytecaskdb_storage_engine = {
    MYSQL_HANDLERTON_INTERFACE_VERSION};

maria_declare_plugin(ha_bytecaskdb) {
    MYSQL_STORAGE_ENGINE_PLUGIN,
    &bytecaskdb_storage_engine,
    "bytecaskdb",
    "ByteCaskDB Authors",
    "ByteCaskDB storage engine",
    PLUGIN_LICENSE_GPL,
    bytecaskdb::bytecaskdb_init,
    bytecaskdb::bytecaskdb_deinit,
    0x0002,           // version 0.2
    nullptr,          // status variables
    bytecaskdb_system_variables,
    "0.2",            // version string
    MariaDB_PLUGIN_MATURITY_GAMMA,
} maria_declare_plugin_end;

#endif // !PLUGIN_TESTING
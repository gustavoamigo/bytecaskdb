// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// pg_session.cppm — PostgreSQL wire-protocol session state machine and worker
// pool (docs/server_design.md, docs/session_design.md).
//
// A Session is a plain data structure with no thread and no lock: it holds the
// startup parameters, the block status (I, T, E), the open Transaction handle,
// the prepared statements and portals, and the pending implicit block. A
// worker in Pool runs one session's queued messages up to the next
// ReadyForQuery, then puts the session behind the others.

module;
#include <pthread.h>
#include <sched.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <tuple>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

export module bytecask.sql.pg_session;

import bytecask.sql.api;
import bytecask.sql.parser;
import bytecask.sql.pg_wire;
import bytecask.sql.pg_text;
import bytecask.sql.tsearch;

export namespace bytecask::sql::pg {

// The timeouts that end an idle session (docs/session_design.md, *Timeouts*).
// Startup ends a connection that has not finished its startup in time, as
// PostgreSQL's authentication_timeout does.
enum class Timeout : std::uint8_t { None, Startup, IdleInTransaction, Transaction, IdleSession };

// Every session's cancel key, as BackendKeyData gave it to its client: a
// CancelRequest naming one cancels that session's running statement. Shared
// by every session of a server; one mutex, held only to add, remove or cancel.
class CancelRegistry {
public:
  struct Key {
    std::int32_t pid;
    std::int32_t secret;
  };

  // Registers the flag under a process id no other session holds and a
  // random secret.
  auto add(CancelFlag& flag) -> Key {
    std::lock_guard<std::mutex> lock{mu_};
    for (;;) {
      auto pid = next_pid_;
      next_pid_ = next_pid_ == std::numeric_limits<std::int32_t>::max() ? 1 : next_pid_ + 1;
      if (entries_.contains(pid)) continue;
      auto secret = static_cast<std::int32_t>(random_());
      entries_.emplace(pid, Entry{secret, &flag});
      return {pid, secret};
    }
  }

  void remove(std::int32_t pid) noexcept {
    std::lock_guard<std::mutex> lock{mu_};
    entries_.erase(pid);
  }

  // Sets the flag of the session the key names; does nothing for a key no
  // session holds, or a wrong secret.
  void cancel(std::int32_t pid, std::int32_t secret) noexcept {
    std::lock_guard<std::mutex> lock{mu_};
    if (auto it = entries_.find(pid); it != entries_.end() && it->second.secret == secret) it->second.flag->cancel();
  }

private:
  struct Entry {
    std::int32_t secret;
    CancelFlag* flag;
  };
  std::mutex mu_;
  std::unordered_map<std::int32_t, Entry> entries_;
  std::int32_t next_pid_{1};
  std::random_device random_;
};

struct SessionConfig {
  std::string database;  // the one name a client may connect to
  // docs/session_design.md, *Timeouts*; 0 turns one off.
  std::chrono::milliseconds idle_in_transaction_timeout{60'000};  // FATAL 25P03
  std::chrono::milliseconds statement_timeout{0};                 // 57014
  std::chrono::milliseconds transaction_timeout{0};               // FATAL 25P04
  std::chrono::milliseconds idle_session_timeout{0};              // FATAL 57P05
  std::chrono::milliseconds startup_timeout{60'000};              // closed, with no reply
  CancelRegistry* cancels{nullptr};  // null: no BackendKeyData, and a CancelRequest cancels nothing
  // docs/session_design.md, *Bounds*: past this many reply bytes the client
  // has not taken, the session runs no further statement until it takes
  // some. Checked between statements, so one statement's reply may pass it.
  // 0: no bound.
  std::size_t max_unsent_bytes{64u << 20};
};

// Once a stop has begun, how long a send waits on a client that takes no
// bytes before the connection is dropped. A client still reading gets its
// reply and the 57P01, however long its result takes.
inline constexpr std::chrono::seconds kStopSendTimeout{10};

// The FATAL 53300 a connection past the limit gets before it is closed.
[[nodiscard]] auto too_many_connections() -> std::string;

}  // namespace bytecask::sql::pg

namespace bytecask::sql::pg {

namespace {

constexpr std::size_t kFlushAt = 64u << 10;

// An error the session raises itself, with its SQLSTATE.
class SessionError : public std::runtime_error {
public:
  SessionError(const std::string& what, const char* sqlstate, std::string hint = {})
      : std::runtime_error{what}, sqlstate_{sqlstate}, hint_{std::move(hint)} {}
  SessionError(const SessionError&) = default;
  SessionError& operator=(const SessionError&) = default;
  ~SessionError() override;  // out of line: anchors the vtable (-Wweak-vtables)
  [[nodiscard]] auto sqlstate() const noexcept -> const char* { return sqlstate_; }
  [[nodiscard]] auto hint() const noexcept -> std::string_view { return hint_; }

private:
  const char* sqlstate_;
  std::string hint_;
};
SessionError::~SessionError() = default;

// SetEncoding is SET client_encoding, the one SET taken: libpq's
// PQsetClientEncoding sends it, and pgtcl's pg_connect calls that.
// Savepoint, RollbackTo and Release are SAVEPOINT, ROLLBACK TO SAVEPOINT and
// RELEASE SAVEPOINT, on the explicit block's transaction.
// SetVariable is a SET or RESET of a run-time parameter the session keeps
// (docs/server_design.md, *Run-time parameters*), RESET ALL included;
// SetCharacteristics is SET SESSION CHARACTERISTICS AS TRANSACTION.
enum class Control {
  Begin, Commit, Rollback, SetEncoding, SetTransaction, SetCharacteristics, SetVariable, Savepoint, RollbackTo, Release
};

// The isolation levels a block may name, as SHOW reports them. Serializable
// runs the embedded API's Isolation::Serializable; the other three run its
// snapshot isolation, which is what REPEATABLE READ asks and more than the
// other two do: the session keeps them to report them, and to tell, as
// PostgreSQL does, whether a SET TRANSACTION changes the level.
enum class IsolationLevel { ReadUncommitted, ReadCommitted, RepeatableRead, Serializable };

auto isolation_name(IsolationLevel level) -> std::string_view {
  switch (level) {
    case IsolationLevel::ReadUncommitted: return "read uncommitted";
    case IsolationLevel::ReadCommitted: return "read committed";
    case IsolationLevel::RepeatableRead: return "repeatable read";
    case IsolationLevel::Serializable: return "serializable";
  }
  return "read committed";
}

auto api_isolation(IsolationLevel level) -> Isolation {
  return level == IsolationLevel::Serializable ? Isolation::Serializable : Isolation::Snapshot;
}

// SET TRANSACTION's modes, and the order they were written in: PostgreSQL
// checks each as it comes.
// The last of each mode is what a BEGIN outside a block starts with; each
// entry of `order` holds its own value, for a mode written more than once.
struct TransactionModes {
  enum class Mode : std::uint8_t { Isolation, ReadOnly, Deferrable };
  struct Entry {
    Mode mode{Mode::Isolation};
    IsolationLevel level{IsolationLevel::ReadCommitted};  // Isolation
    bool on{false};  // ReadOnly: READ ONLY; Deferrable: DEFERRABLE
  };
  std::optional<IsolationLevel> isolation;  // an ISOLATION LEVEL was given
  std::optional<bool> read_only;   // READ ONLY (true) or READ WRITE (false)
  std::optional<bool> deferrable;  // DEFERRABLE (true) or NOT DEFERRABLE (false)
  std::vector<Entry> order;
  void add_isolation(IsolationLevel level) {
    isolation = level;
    order.push_back({Mode::Isolation, level, false});
  }
  void add_flag(Mode mode, bool on) {
    (mode == Mode::ReadOnly ? read_only : deferrable) = on;
    order.push_back({mode, IsolationLevel::ReadCommitted, on});
  }
};

// A run-time parameter of the session (docs/server_design.md, *Run-time
// parameters*), transactional as PostgreSQL's are: `session` is what SET and
// RESET leave, `local` what SET LOCAL leaves until the block ends.
template <typename T>
struct Setting {
  T session;
  std::optional<T> local;
  [[nodiscard]] auto value() const -> T { return local.value_or(session); }
  void set(T v) {
    session = v;
    local.reset();  // a SET overrides a SET LOCAL of the same block
  }
};

// default_transaction_isolation, default_transaction_read_only and
// default_transaction_deferrable: what a block or an autocommit statement
// starts with when its BEGIN names no mode.
// session_replication_role, kept here for its transactional SET LOCAL: origin,
// replica or local, the strings themselves. Replica turns foreign keys off
// (ExecutionOptions::check_foreign_keys).
struct TransactionDefaults {
  Setting<IsolationLevel> isolation{IsolationLevel::ReadCommitted, {}};
  Setting<bool> read_only{false, {}};
  Setting<bool> deferrable{false, {}};
  Setting<std::string_view> replication_role{"origin", {}};
  // default_text_search_config, which a statement reads as it runs
  // (ExecutionOptions::text_search_config).
  Setting<tsearch::Config> text_search_config{tsearch::default_config(), {}};
  void end_block() {
    isolation.local.reset();
    read_only.local.reset();
    deferrable.local.reset();
    replication_role.local.reset();
    text_search_config.local.reset();
  }
};

// A statement's text as the session takes it: nothing, a transaction
// control word, or a statement for the layer.
struct Classified {
  // Call: CALL of a procedure. Stat: the one pg_stat_database query HammerDB's
  // monitor sends (docs/procedures_design.md, *Wire protocol for CALL*).
  // Stats: the one query of pg_stat_bytecask (docs/server_design.md, *Reading
  // the counters*).
  // Show: SHOW of a run-time parameter the session keeps.
  enum class Kind { Empty, Control, Sql, Cursor, Call, Stat, Stats, Show } kind{Kind::Empty};
  Control control{Control::Begin};
  std::string sql;       // Sql: the one statement, without its trailing ';'
  std::string encoding;  // SetEncoding: PostgreSQL's name for it
  TransactionModes modes;  // SetTransaction, SetCharacteristics and Begin
  std::optional<ast::VariableStatement> variable;  // SetVariable and Show
  std::optional<ast::CursorStatement> cursor;  // Cursor: DECLARE, FETCH, MOVE or CLOSE
  std::optional<ast::Call> call;               // Call
  std::string name;                            // Savepoint, RollbackTo and Release: the savepoint's, folded
};

// HammerDB's monitor reads its transaction count with this query alone,
// compared without white space and case.
constexpr std::string_view kTransactionCountQuery = "SELECTSUM(XACT_COMMIT+XACT_ROLLBACK)FROMPG_STAT_DATABASE";

auto upper_words(std::string_view s) -> std::vector<std::string> {
  std::vector<std::string> out;
  std::string w;
  for (auto c : s) {
    if (std::isspace(static_cast<unsigned char>(c)) != 0) {
      if (!w.empty()) out.push_back(std::exchange(w, {}));
    } else {
      w.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
  }
  if (!w.empty()) out.push_back(w);
  return out;
}

// Where the first statement ends: the first ';' outside a string, a quoted
// name and a comment, or the end. `rest_blank` says whether only white
// space, ';' and comments follow it.
auto first_statement(std::string_view s, bool& rest_blank) -> std::size_t {
  std::size_t end = s.size();
  std::size_t i = 0;
  auto skip = [&](std::size_t& k) -> bool {  // a comment or quoted text from k; true if one was skipped
    if (s.compare(k, 2, "--") == 0) {
      auto nl = s.find('\n', k);
      k = nl == std::string_view::npos ? s.size() : nl + 1;
      return true;
    }
    if (s.compare(k, 2, "/*") == 0) {
      auto close = s.find("*/", k + 2);
      k = close == std::string_view::npos ? s.size() : close + 2;
      return true;
    }
    // A dollar-quoted string, $$…$$ or $tag$…$tag$, as a procedure's body is
    // written. A '$' inside a name (a$b) or before a digit ($1) opens none.
    auto ident = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$'; };
    if (s[k] == '$' && (k == 0 || !ident(s[k - 1]))) {
      auto t = k + 1;
      if (t < s.size() && std::isdigit(static_cast<unsigned char>(s[t])) == 0) {
        while (t < s.size() && s[t] != '$' && ident(s[t])) ++t;
      }
      if (t < s.size() && s[t] == '$') {
        auto tag = s.substr(k, t + 1 - k);
        auto close = s.find(tag, t + 1);
        k = close == std::string_view::npos ? s.size() : close + tag.size();
        return true;
      }
    }
    if (s[k] == '\'' || s[k] == '"') {
      auto q = s[k];
      ++k;
      while (k < s.size()) {
        if (s[k] == q) {
          if (k + 1 < s.size() && s[k + 1] == q) {
            k += 2;  // '' or "" inside
            continue;
          }
          ++k;
          break;
        }
        ++k;
      }
      return true;
    }
    return false;
  };
  while (i < s.size()) {
    if (skip(i)) continue;
    if (s[i] == ';') {
      end = i;
      break;
    }
    ++i;
  }
  rest_blank = true;
  for (auto k = end; k < s.size();) {
    if (s[k] == ';' || std::isspace(static_cast<unsigned char>(s[k])) != 0) {
      ++k;
      continue;
    }
    if (s.compare(k, 2, "--") == 0 || s.compare(k, 2, "/*") == 0) {
      (void)skip(k);
      continue;
    }
    rest_blank = false;
    break;
  }
  return end;
}

// The client encodings taken, by PostgreSQL's name for them: UTF8, with its
// alias UNICODE, and SQL_ASCII, which PostgreSQL converts nothing for.
// Matched as PostgreSQL matches a name: any case, punctuation ignored.
auto client_encoding(std::string_view value) -> std::optional<std::string_view> {
  std::string norm;
  for (auto c : value) {
    if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
      norm.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
  }
  if (norm == "utf8" || norm == "unicode") return "UTF8";
  if (norm == "sqlascii") return "SQL_ASCII";
  return std::nullopt;
}

[[noreturn]] void unsupported_encoding(std::string_view value) {
  throw SessionError("client_encoding \"" + std::string{value} + "\" is not supported: the server speaks UTF8",
                     "22023");
}

// A startup setting refused: the FATAL it is sent as.
struct StartupRefusal {
  const char* sqlstate;
  std::string message;
  std::string detail{};
  std::string hint{};
};

auto lower(std::string_view word) -> std::string {
  std::string out;
  for (auto c : word) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return out;
}

auto trimmed(std::string_view s) -> std::string_view {
  auto space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
  while (!s.empty() && space(s.front())) s.remove_prefix(1);
  while (!s.empty() && space(s.back())) s.remove_suffix(1);
  return s;
}

auto invalid_value(std::string_view name, std::string_view value, std::string detail = {}, std::string hint = {})
    -> StartupRefusal {
  return {"22023", "invalid value for parameter \"" + std::string{name} + "\": \"" + std::string{value} + "\"",
          std::move(detail), std::move(hint)};
}

// DateStyle as PostgreSQL 17's check_datestyle reads it: a comma-separated
// list naming an output style and a field order. A word naming a style or an
// order already named otherwise conflicts; German sets DMY and DEFAULT sets
// ISO, MDY only where no word named them. Taken when it asks for the
// server's ISO, MDY (docs/server_design.md, *Startup*).
auto check_datestyle(std::string_view name, std::string_view value) -> std::optional<StartupRefusal> {
  enum class Style { Iso, Sql, Postgres, German };
  enum class Order { Ymd, Dmy, Mdy };
  std::optional<Style> style;  // as named
  std::optional<Order> order;  // as named
  std::optional<Style> style_default;
  std::optional<Order> order_default;  // German's DMY, or DEFAULT's
  bool conflict = false;
  auto set_style = [&](Style s) {
    if (style && *style != s) conflict = true;
    style = s;
  };
  auto set_order = [&](Order o) {
    if (order && *order != o) conflict = true;
    order = o;
  };
  std::string_view rest = value;
  for (;;) {
    auto comma = rest.find(',');
    auto item = trimmed(rest.substr(0, comma));
    if (item.size() >= 2 && item.front() == '"' && item.back() == '"') {
      item = item.substr(1, item.size() - 2);
    } else if (item.empty() ||
               std::ranges::any_of(item, [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; })) {
      return invalid_value(name, value, "List syntax is invalid.");
    }
    const auto tok = lower(item);
    if (tok == "iso") {
      set_style(Style::Iso);
    } else if (tok == "sql") {
      set_style(Style::Sql);
    } else if (tok.starts_with("postgres")) {
      set_style(Style::Postgres);
    } else if (tok == "german") {
      set_style(Style::German);
      order_default = Order::Dmy;
    } else if (tok == "ymd") {
      set_order(Order::Ymd);
    } else if (tok == "dmy" || tok.starts_with("euro")) {
      set_order(Order::Dmy);
    } else if (tok == "mdy" || tok == "us" || tok.starts_with("noneuro")) {
      set_order(Order::Mdy);
    } else if (tok == "default") {
      style_default = Style::Iso;
      order_default = Order::Mdy;
    } else {
      return invalid_value(name, value, "Unrecognized key word: \"" + tok + "\".");
    }
    if (comma == std::string_view::npos) break;
    rest.remove_prefix(comma + 1);
  }
  if (conflict) return invalid_value(name, value, "Conflicting \"datestyle\" specifications.");
  const auto final_style = style.value_or(style_default.value_or(Style::Iso));
  const auto final_order = order.value_or(order_default.value_or(Order::Mdy));
  if (final_style == Style::Iso && final_order == Order::Mdy) return std::nullopt;
  return StartupRefusal{"0A000", "DateStyle \"" + std::string{value} + "\" is not supported: the server writes ISO, MDY"};
}

// extra_float_digits, read as PostgreSQL's parse_int reads an integer
// setting (a fraction is rounded). 1 to 3 ask for the shortest exact text,
// which the layer writes. The value taken, or the refusal.
auto check_extra_float_digits(std::string_view name, std::string_view value)
    -> std::variant<int, StartupRefusal> {
  const auto text = std::string{trimmed(value)};
  if (text.empty()) return invalid_value(name, value);
  char* end = nullptr;
  errno = 0;
  const auto d = std::strtod(text.c_str(), &end);
  if (end != text.c_str() + text.size() || errno == ERANGE || !std::isfinite(d)) return invalid_value(name, value);
  const auto rounded = std::rint(d);
  if (rounded < std::numeric_limits<int>::min() || rounded > std::numeric_limits<int>::max()) {
    return invalid_value(name, value, {}, "Value exceeds integer range.");
  }
  const auto digits = static_cast<int>(rounded);
  if (digits < -15 || digits > 3) {
    return StartupRefusal{"22023", std::to_string(digits) + " is outside the valid range for parameter \"" +
                                       std::string{name} + "\" (-15 .. 3)"};
  }
  if (digits <= 0) {
    return StartupRefusal{"0A000", "extra_float_digits " + std::to_string(digits) +
                                       " is not supported: the server writes the shortest exact text (1 to 3)"};
  }
  return digits;
}

// The four PostgreSQL settings startup reads; their names match in any case.
auto startup_settings_read(std::string_view name) -> bool {
  const auto key = lower(name);
  return key == "datestyle" || key == "extra_float_digits" || key == "timezone" || key == "intervalstyle";
}

auto check_timezone(std::string_view value) -> std::optional<StartupRefusal> {
  const auto zone = lower(trimmed(value));
  if (zone == "utc" || zone == "etc/utc" || zone == "gmt" || zone == "etc/gmt") return std::nullopt;
  return StartupRefusal{"0A000", "TimeZone \"" + std::string{value} + "\" is not supported: the server runs in UTC"};
}

auto check_intervalstyle(std::string_view name, std::string_view value) -> std::optional<StartupRefusal> {
  const auto style = lower(value);
  if (style == "postgres") return std::nullopt;
  if (style == "postgres_verbose" || style == "sql_standard" || style == "iso_8601") {
    return StartupRefusal{"0A000",
                          "IntervalStyle \"" + std::string{value} + "\" is not supported: the server writes postgres"};
  }
  return invalid_value(name, value, {}, "Available values: postgres, postgres_verbose, sql_standard, iso_8601.");
}

constexpr std::string_view kServerVersion = "17.0";
constexpr std::string_view kDateStyle = "ISO, MDY";
constexpr std::string_view kIntervalStyle = "postgres";
constexpr std::string_view kTimeZone = "UTC";

// The server's fixed settings SHOW reads (docs/server_design.md, *Run-time
// parameters*): the lower-case name it is looked up by, PostgreSQL's
// spelling of it (SHOW's column), and its value. Three take the session's
// value, and have none here.
struct FixedSetting {
  std::string_view key;
  std::string_view spelling;
  std::optional<std::string_view> value;
};
constexpr std::array kFixedSettings{
    FixedSetting{"server_version", "server_version", kServerVersion},
    FixedSetting{"server_version_num", "server_version_num", "170000"},
    FixedSetting{"server_encoding", "server_encoding", "UTF8"},
    FixedSetting{"datestyle", "DateStyle", kDateStyle},
    FixedSetting{"intervalstyle", "IntervalStyle", kIntervalStyle},
    FixedSetting{"timezone", "TimeZone", kTimeZone},
    FixedSetting{"integer_datetimes", "integer_datetimes", "on"},
    FixedSetting{"standard_conforming_strings", "standard_conforming_strings", "on"},
    FixedSetting{"max_identifier_length", "max_identifier_length", "63"},
    FixedSetting{"is_superuser", "is_superuser", "off"},
    FixedSetting{"extra_float_digits", "extra_float_digits", std::nullopt},
    FixedSetting{"application_name", "application_name", std::nullopt},
};

auto fixed_setting(std::string_view key) -> const FixedSetting* {
  for (const auto& s : kFixedSettings) {
    if (s.key == key) return &s;
  }
  return nullptr;
}

auto upper(std::string_view word) -> std::string {
  std::string out;
  for (auto c : word) out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  return out;
}

// A statement's words as written, split at white space and at each comma,
// a comma being a word of its own: what transaction_modes reads.
auto mode_words(std::string_view sql) -> std::vector<std::string> {
  std::vector<std::string> words;
  std::string w;
  auto flush = [&] {
    if (!w.empty()) words.push_back(std::exchange(w, {}));
  };
  for (auto ch : sql) {
    if (ch == ',') {
      flush();
      words.emplace_back(",");
    } else if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      flush();
    } else {
      w.push_back(ch);
    }
  }
  flush();
  return words;
}

// The mode list of SET TRANSACTION, BEGIN, START TRANSACTION and SET SESSION
// CHARACTERISTICS AS TRANSACTION, as PostgreSQL's transaction_mode_list reads
// it: ISOLATION LEVEL …, READ ONLY, READ WRITE, [NOT] DEFERRABLE, one or
// more, a comma allowed between two of them and nowhere else. `words` are
// the statement's mode_words; `first` counts those before the list.
auto transaction_modes(const std::vector<std::string>& words, std::size_t first) -> TransactionModes {
  auto syntax_error = [&](std::size_t k) {
    if (k >= words.size()) return SessionError("syntax error at end of input", "42601");
    return SessionError("syntax error at or near \"" + words[k] + "\"", "42601");
  };
  TransactionModes modes;
  using Mode = TransactionModes::Mode;
  auto want_item = true;  // at the start, and after a comma
  for (auto i = first; i < words.size();) {
    auto at = [&](std::size_t k) { return i + k < words.size() ? upper(words[i + k]) : std::string{}; };
    if (at(0) == ",") {
      if (want_item) throw syntax_error(i);
      want_item = true;
      ++i;
      continue;
    }
    want_item = false;
    if (at(0) == "ISOLATION") {
      if (at(1) != "LEVEL") throw syntax_error(i + 1);
      if (at(2) == "SERIALIZABLE") {
        modes.add_isolation(IsolationLevel::Serializable);
        i += 3;
        continue;
      }
      if (at(2) == "REPEATABLE" && at(3) == "READ") {
        modes.add_isolation(IsolationLevel::RepeatableRead);
      } else if (at(2) == "READ" && at(3) == "COMMITTED") {
        modes.add_isolation(IsolationLevel::ReadCommitted);
      } else if (at(2) == "READ" && at(3) == "UNCOMMITTED") {
        modes.add_isolation(IsolationLevel::ReadUncommitted);
      } else {
        throw syntax_error(at(2) == "REPEATABLE" || at(2) == "READ" ? i + 3 : i + 2);
      }
      i += 4;
    } else if (at(0) == "READ") {
      if (at(1) != "ONLY" && at(1) != "WRITE") throw syntax_error(i + 1);
      modes.add_flag(Mode::ReadOnly, at(1) == "ONLY");
      i += 2;
    } else if (at(0) == "DEFERRABLE") {
      modes.add_flag(Mode::Deferrable, true);
      i += 1;
    } else if (at(0) == "NOT") {
      if (at(1) != "DEFERRABLE") throw syntax_error(i + 1);
      modes.add_flag(Mode::Deferrable, false);
      i += 2;
    } else {
      throw syntax_error(i);
    }
  }
  if (want_item) throw syntax_error(words.size());
  return modes;
}

// The run-time parameters the session keeps (docs/server_design.md,
// *Run-time parameters*): the transaction modes, their defaults, and
// client_encoding for SHOW.
constexpr std::string_view kTransactionIsolation = "transaction_isolation";
constexpr std::string_view kTransactionReadOnly = "transaction_read_only";
constexpr std::string_view kTransactionDeferrable = "transaction_deferrable";
constexpr std::string_view kDefaultIsolation = "default_transaction_isolation";
constexpr std::string_view kDefaultReadOnly = "default_transaction_read_only";
constexpr std::string_view kDefaultDeferrable = "default_transaction_deferrable";
constexpr std::string_view kReplicationRole = "session_replication_role";
constexpr std::string_view kTextSearchConfig = "default_text_search_config";

// A parameter's name as PostgreSQL's lookup matches it: any case, so that a
// quoted "Transaction_Isolation" is transaction_isolation. An error names the
// parameter as written, as PostgreSQL's does; SHOW's column, by this name.
auto parameter_key(std::string_view name) -> std::string { return lower(name); }

auto session_variable(const ast::VariableStatement& v) -> bool {
  using Kind = ast::VariableStatement::Kind;
  if (v.kind == Kind::ResetAll) return true;
  if (v.kind == Kind::Other) return false;
  const auto key = parameter_key(v.name);
  for (auto name : {kTransactionIsolation, kTransactionReadOnly, kTransactionDeferrable, kDefaultIsolation,
                    kDefaultReadOnly, kDefaultDeferrable, kReplicationRole, kTextSearchConfig}) {
    if (key == name) return true;
  }
  return v.kind == Kind::Show && (key == "client_encoding" || fixed_setting(key) != nullptr);
}

// A SET's one value, as PostgreSQL's set_config_option takes it.
auto one_value(const ast::VariableStatement& v) -> const std::string& {
  if (v.values.size() != 1) throw SessionError("SET " + v.name + " takes only one argument", "22023");
  return v.values.front();
}

// An isolation level's name, matched as PostgreSQL's enum parameter matches
// it: any case, nothing else.
auto isolation_value(const std::string& name, const std::string& value) -> IsolationLevel {
  std::string lower;
  for (auto c : value) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  for (auto level : {IsolationLevel::Serializable, IsolationLevel::RepeatableRead, IsolationLevel::ReadCommitted,
                     IsolationLevel::ReadUncommitted}) {
    if (lower == isolation_name(level)) return level;
  }
  throw SessionError("invalid value for parameter \"" + name + "\": \"" + value + "\"", "22023",
                     "Available values: serializable, repeatable read, read committed, read uncommitted.");
}

// session_replication_role's value, matched as PostgreSQL's enum parameter
// matches it: any case, nothing else. Every session is a superuser, so any
// may set it (TransactionOptions::user).
auto replication_role_value(const std::string& name, const std::string& value) -> std::string_view {
  std::string lower;
  for (auto c : value) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  for (std::string_view role : {"origin", "replica", "local"}) {
    if (lower == role) return role;
  }
  throw SessionError("invalid value for parameter \"" + name + "\": \"" + value + "\"", "22023",
                     "Available values: origin, replica, local.");
}

// default_text_search_config's value: a configuration's name, qualified or
// not, as PostgreSQL's check of it reads one. No number is a name.
auto text_search_config_value(const std::string& name, const std::string& value) -> tsearch::Config {
  auto config = tsearch::config_of(value);
  if (config) return *config;
  const auto number = !value.empty() && std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; });
  const auto& f = config.error();
  if (!number && f.state.view() == kSyntaxError.view()) throw SessionError(f.message, "42601");
  if (!number && f.state.view() == kFeatureNotSupported.view()) throw SessionError(f.message, "0A000");
  throw SessionError("invalid value for parameter \"" + name + "\": \"" + value + "\"", "22023");
}

// A Boolean, as PostgreSQL's parse_bool reads it: a prefix of true, false,
// yes or no, on, of(f), 1 or 0, any case.
auto bool_value(const std::string& name, const std::string& value) -> bool {
  auto prefix_of = [&](std::string_view word, std::size_t at_least) {
    if (value.size() < at_least || value.size() > word.size()) return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(value[i])) != word[i]) return false;
    }
    return true;
  };
  if (prefix_of("true", 1) || prefix_of("yes", 1) || prefix_of("on", 2) || value == "1") return true;
  if (prefix_of("false", 1) || prefix_of("no", 1) || prefix_of("off", 2) || value == "0") return false;
  throw SessionError("parameter \"" + name + "\" requires a Boolean value", "22023");
}

auto classify(std::string_view text, const char* several_state, std::string_view several_message) -> Classified {
  auto rest_blank = true;
  auto end = first_statement(text, rest_blank);
  if (!rest_blank) throw SessionError(std::string{several_message}, several_state);
  auto sql = text.substr(0, end);
  while (!sql.empty() && std::isspace(static_cast<unsigned char>(sql.back())) != 0) sql.remove_suffix(1);
  auto words = upper_words(sql);
  Classified out;
  if (words.empty()) return out;
  const auto& w = words[0];
  auto only = [&](std::size_t n) {
    // Words past the first n, bar one WORK or TRANSACTION, are a mode or a
    // clause the session does not take.
    auto extra = words.size() > n && (words[n] == "WORK" || words[n] == "TRANSACTION") ? n + 1 : n;
    if (words.size() > extra) throw SessionError(w + " with options is not supported", "0A000");
  };
  // The statements with a mode list are read by mode_words, a comma a word of its own.
  const auto mw = mode_words(sql);
  auto mode = [&](std::size_t k) { return k < mw.size() ? upper(mw[k]) : std::string{}; };
  if (mode(0) == "BEGIN") {
    auto first = mode(1) == "WORK" || mode(1) == "TRANSACTION" ? std::size_t{2} : std::size_t{1};
    auto modes = mw.size() > first ? transaction_modes(mw, first) : TransactionModes{};
    return {Classified::Kind::Control, Control::Begin, {}, {}, modes};
  }
  if (mode(0) == "START") {
    if (mode(1) != "TRANSACTION") throw SessionError("syntax error at or near \"START\"", "42601");
    auto modes = mw.size() > 2 ? transaction_modes(mw, 2) : TransactionModes{};
    return {Classified::Kind::Control, Control::Begin, {}, {}, modes};
  }
  if (w == "COMMIT" || w == "END") {
    only(1);
    return {Classified::Kind::Control, Control::Commit, {}, {}};
  }
  // SAVEPOINT name, RELEASE [SAVEPOINT] name, ROLLBACK [WORK | TRANSACTION] TO [SAVEPOINT] name:
  // read by PostgreSQL's grammar, which folds the name.
  auto rollback_to = w == "ROLLBACK" && words.size() > 1 &&
                     (words[1] == "TO" || (words.size() > 2 && (words[1] == "WORK" || words[1] == "TRANSACTION") && words[2] == "TO"));
  if (w == "SAVEPOINT" || w == "RELEASE" || rollback_to) {
    auto sp = ast::parse_savepoint(sql);
    if (!sp) throw SessionError("syntax error at or near \"" + w + "\"", "42601");
    using Kind = ast::SavepointStatement::Kind;
    auto control = sp->kind == Kind::Savepoint ? Control::Savepoint : sp->kind == Kind::Release ? Control::Release : Control::RollbackTo;
    Classified c;
    c.kind = Classified::Kind::Control;
    c.control = control;
    c.name = std::move(sp->name);
    return c;
  }
  if (w == "ROLLBACK" || w == "ABORT") {
    only(1);
    return {Classified::Kind::Control, Control::Rollback, {}, {}};
  }
  if (mode(0) == "SET" && mode(1) == "TRANSACTION") {
    auto modes = transaction_modes(mw, 2);
    return {Classified::Kind::Control, Control::SetTransaction, {}, {}, modes};
  }
  // SET LOCAL TRANSACTION and SET SESSION TRANSACTION are SET TRANSACTION in
  // PostgreSQL: either way the modes last only for the block that is open.
  if (mode(0) == "SET" && (mode(1) == "LOCAL" || mode(1) == "SESSION") && mode(2) == "TRANSACTION") {
    auto modes = transaction_modes(mw, 3);
    return {Classified::Kind::Control, Control::SetTransaction, {}, {}, modes};
  }
  if (mode(0) == "SET" && mode(1) == "SESSION" && mode(2) == "CHARACTERISTICS" && mode(3) == "AS" &&
      mode(4) == "TRANSACTION") {
    auto modes = transaction_modes(mw, 5);
    return {Classified::Kind::Control, Control::SetCharacteristics, {}, {}, modes};
  }
  if (w == "SET") {
    // SET [SESSION] client_encoding {TO | =} 'UTF8': the server speaks UTF8,
    // so only the encodings client_encoding() takes are.
    std::string spaced;
    for (auto ch : sql) {
      if (ch == '=') {
        spaced += " = ";
      } else if (ch != '\'' && ch != '"') {
        spaced.push_back(ch);
      }
    }
    auto set = upper_words(spaced);
    std::size_t at = set.size() > 1 && set[1] == "SESSION" ? 2 : 1;
    if (set.size() == at + 3 && set[at] == "CLIENT_ENCODING" && (set[at + 1] == "TO" || set[at + 1] == "=")) {
      auto encoding = client_encoding(set[at + 2]);
      if (!encoding) unsupported_encoding(set[at + 2]);
      return {Classified::Kind::Control, Control::SetEncoding, {}, std::string{*encoding}};
    }
  }
  if (w == "SET" || w == "SHOW" || w == "RESET") {
    // The run-time parameters the session keeps, read by PostgreSQL's
    // grammar; any other is refused below.
    if (auto v = ast::parse_variable(sql); v && session_variable(*v)) {
      out.kind = v->kind == ast::VariableStatement::Kind::Show ? Classified::Kind::Show : Classified::Kind::Control;
      out.control = Control::SetVariable;
      out.variable = std::move(*v);
      return out;
    }
  }
  if (w == "CALL" || w.starts_with("CALL(")) {
    out.kind = Classified::Kind::Call;
    out.call = ast::parse_call(sql);
    out.sql = std::string{sql};
    return out;
  }
  {
    std::string squeezed;
    for (const auto& word : words) squeezed += word;
    if (squeezed == kTransactionCountQuery) {
      out.kind = Classified::Kind::Stat;
      return out;
    }
  }
  if (w == "DECLARE" || w == "FETCH" || w == "MOVE" || w == "CLOSE") {
    out.kind = Classified::Kind::Cursor;
    out.cursor = ast::parse_cursor(sql);
    return out;
  }
  if (words == std::vector<std::string>{"SELECT", "*", "FROM", "PG_STAT_BYTECASK"}) {
    out.kind = Classified::Kind::Stats;
    return out;
  }
  for (const auto* word : {"SET", "SHOW", "RESET", "PREPARE", "EXECUTE", "DEALLOCATE", "COPY",
                           "DISCARD", "LISTEN", "UNLISTEN", "NOTIFY", "LOCK"}) {
    if (w == word) throw SessionError(w + " is not supported", "0A000");
  }
  out.kind = Classified::Kind::Sql;
  out.sql = std::string{sql};
  return out;
}

auto command_tag(Command c, const Rows& r) -> std::string {
  switch (c) {
    case Command::Select: return "SELECT " + std::to_string(r.rows.size());
    case Command::Insert: return "INSERT 0 " + std::to_string(r.affected);
    case Command::Update: return "UPDATE " + std::to_string(r.affected);
    case Command::Delete: return "DELETE " + std::to_string(r.affected);
    case Command::CreateTable: return "CREATE TABLE";
    // As PostgreSQL: SELECT n for the rows written, CREATE TABLE AS when the
    // query did not run (WITH NO DATA, or IF NOT EXISTS skipped it).
    case Command::CreateTableAs:
    case Command::SelectInto: return r.affected >= 0 ? "SELECT " + std::to_string(r.affected) : "CREATE TABLE AS";
    case Command::CreateIndex: return "CREATE INDEX";
    case Command::DropTable: return "DROP TABLE";
    case Command::DropIndex: return "DROP INDEX";
    case Command::AlterTable: return "ALTER TABLE";
    case Command::CreateView: return "CREATE VIEW";
    case Command::DropView: return "DROP VIEW";
    case Command::CreateProcedure: return "CREATE PROCEDURE";
    case Command::DropProcedure: return "DROP PROCEDURE";
    case Command::CreateRole: return "CREATE ROLE";
    case Command::DropRole: return "DROP ROLE";
    case Command::Grant: return "GRANT";
    case Command::Revoke: return "REVOKE";
    case Command::CreateDomain: return "CREATE DOMAIN";
    case Command::CreateType: return "CREATE TYPE";
    case Command::CreateSequence: return "CREATE SEQUENCE";
    case Command::DropDomain: return "DROP DOMAIN";
    case Command::DropType: return "DROP TYPE";
    case Command::DropSequence: return "DROP SEQUENCE";
    case Command::CreateSchema: return "CREATE SCHEMA";
    case Command::DropSchema: return "DROP SCHEMA";
  }
  return {};
}

// A byte offset into `text` as PostgreSQL's position: one-based, in
// characters (UTF-8 lead bytes).
auto char_position(std::string_view text, std::int32_t byte) -> std::int32_t {
  std::int32_t n = 1;
  for (std::size_t i = 0; i < text.size() && std::cmp_less(i, byte); ++i) {
    if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) ++n;
  }
  return n;
}

struct Prepared {
  Classified::Kind kind{Classified::Kind::Empty};
  Control control{Control::Begin};
  std::string encoding;            // SetEncoding
  TransactionModes modes;          // SetTransaction, SetCharacteristics, Begin
  std::string name;                // Savepoint, RollbackTo, Release
  std::optional<ast::VariableStatement> variable;  // SetVariable, Show
  // Sql, and a DECLARE's query: its text, and the record Parse fixed
  // (docs/server_design.md, *Extended query*). Each use resolves the text
  // where it runs: through the open block, or in autocommit.
  std::string sql;
  std::optional<StatementRecord> record;
  std::optional<ast::CursorStatement> cursor;  // Cursor
  // The parameter types Parse named, 0 for one it left to the server: they
  // pick a binary jsonb parameter's form (json's, OID 114), nothing else.
  std::vector<std::int32_t> client_types;
};

// A session's cursor. A hold cursor
// (WITH HOLD, or any DECLARE outside a block) outlives the transaction it was
// declared in; the others are the transaction's.
struct SessionCursor {
  Cursor cursor;
  bool hold{false};
};

// What a cursor statement answers: rows (FETCH) and the command tag.
struct CursorReply {
  Rows rows;
  bool returns_rows{false};
  std::string tag;
};

struct Portal {
  Prepared prepared;
  std::vector<Value> params;
  // What its plan reads, bound in a block: a DDL of the block on it is 55006
  // while the portal lives (Transaction::bind_portal).
  std::shared_ptr<const PortalReads> reads;
  std::size_t savepoints{0};  // the block's savepoints when it was bound: a ROLLBACK TO past them drops it
  // Bind's result formats: none (all text), one for every column, or one each.
  std::vector<std::int16_t> result_formats;
};

}  // namespace

export class Session {
public:
  Session(Database& db, const SessionConfig& cfg, std::function<void(std::string_view)> on_flush = {})
      : db_{db}, cfg_{cfg}, on_flush_{std::move(on_flush)}, opened_{std::chrono::steady_clock::now()} {}

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  ~Session() { close(); }

  // A connection past --max-connections, taken in so that a CancelRequest
  // on it still cancels: its startup packet is read, and anything but a
  // cancel, SSLRequest or GSSENCRequest is refused with FATAL 53300.
  // Called before the session's first step.
  void admit_cancel_only() noexcept { cancel_only_ = true; }

  void push(Input in) {
    if (ended_) return;
    waiting_for_lookahead_ = false;
    queue_.push_back(std::move(in));
  }

  [[nodiscard]] auto runnable() const noexcept -> bool {
    return !ended_ && !queue_.empty() && !waiting_for_lookahead_;
  }

  [[nodiscard]] auto ended() const noexcept -> bool { return ended_; }

  // Runs queued messages up to the next ReadyForQuery (Startup, Query or Sync),
  // or until the queue is empty, an Execute needs lookahead, or the session ends.
  void step() {
    while (!ended_ && !queue_.empty()) {
      auto in = std::move(queue_.front());
      queue_.pop_front();
      if (!started_) {
        switch (in.kind) {
          case Input::Kind::BadStartupLength:
            fatal("08P01", "invalid length of startup packet");
            return;
          case Input::Kind::EndOfStream:
            close();
            return;
          case Input::Kind::Startup:
            if (startup_packet(in.body)) {
              started_ = true;
              return;
            }
            if (ended_) return;
            break;
          case Input::Kind::Message:
          case Input::Kind::BadMessageLength:
            fatal("08P01", "invalid length of startup packet");
            return;
        }
        continue;
      }

      switch (in.kind) {
        case Input::Kind::BadMessageLength:
        case Input::Kind::BadStartupLength:
          fatal("08P01", "invalid message length");
          return;
        case Input::Kind::EndOfStream:
          close();
          return;
        case Input::Kind::Startup:
          fatal("08P01", "invalid frontend message type 0");
          return;
        case Input::Kind::Message:
          break;
      }

      // A command starts with the first message taken after ReadyForQuery.
      // A cancel from before it, while the session was idle, is dropped; one
      // from after it, even while Parse or a Query compiles, cancels the
      // statement the command runs.
      if (std::exchange(after_ready_, false)) cancel_.reset();
      if (in.type == 'X') {
        close();
        return;
      }
      if (skip_to_sync_ && in.type != 'S') continue;
      Body body{in.body};
      // What Parse, Bind and DECLARE compute of a search ends as a run does.
      const auto search = db_.bound_search(run_options());
      switch (in.type) {
        case 'Q':
          simple(body);
          return;
        case 'P':
        case 'B':
        case 'D':
        case 'C':
          try {
            extended(in.type, body);
          } catch (...) {
            report(last_text_);
            fail_block();
            skip_to_sync_ = true;
          }
          break;
        case 'E':
          try {
            if (!execute(body)) {
              queue_.push_front(std::move(in));
              waiting_for_lookahead_ = true;
              return;
            }
          } catch (...) {
            if (ended_) return;
            report(last_text_);
            fail_block();
            skip_to_sync_ = true;
          }
          break;
        case 'S':
          sync();
          return;
        case 'H':
          flush();
          break;
        case 'F':
          error("0A000", "the function call protocol is not supported");
          skip_to_sync_ = true;
          break;
        default:
          fatal("08P01", std::string{"invalid frontend message type "} + std::to_string(in.type));
          return;
      }
    }
  }

  // Ends the session on server shutdown: sends FATAL 57P01 unless a FATAL was
  // already sent, and rolls back any open transaction.
  void stop() {
    if (!fatal_sent_) fatal("57P01", "terminating connection due to administrator command");
    close();
  }

  // Ends an idle session on the timeout its idle_deadline() named, as
  // PostgreSQL does: FATAL, its transaction rolled back.
  void expire(Timeout kind) {
    switch (kind) {
      case Timeout::IdleInTransaction:
        fatal("25P03", "terminating connection due to idle-in-transaction timeout");
        break;
      case Timeout::Transaction: fatal("25P04", "terminating connection due to transaction timeout"); break;
      case Timeout::IdleSession: fatal("57P05", "terminating connection due to idle-session timeout"); break;
      case Timeout::Startup: close(); break;  // no reply, as PostgreSQL: the client never finished its startup
      case Timeout::None: break;
    }
  }

  // When the session, idle from `now` on, is to be ended, and on which
  // timeout: before startup has finished, the startup timeout; inside a
  // transaction (explicit, failed or implicit) the earlier of
  // idle-in-transaction and the transaction's own; outside one,
  // idle-session. Timeout::None while none applies.
  [[nodiscard]] auto idle_deadline(std::chrono::steady_clock::time_point now) const
      -> std::pair<std::chrono::steady_clock::time_point, Timeout> {
    if (ended_) return {{}, Timeout::None};
    if (!started_) {
      // From the connection's opening, not from the last turn: one that
      // trickles packets (an SSLRequest, then nothing) runs out too.
      if (cfg_.startup_timeout.count() == 0) return {{}, Timeout::None};
      return {opened_ + cfg_.startup_timeout, Timeout::Startup};
    }
    if (!in_block_ && !implicit_) {
      if (cfg_.idle_session_timeout.count() == 0) return {{}, Timeout::None};
      return {now + cfg_.idle_session_timeout, Timeout::IdleSession};
    }
    std::pair<std::chrono::steady_clock::time_point, Timeout> at{{}, Timeout::None};
    if (cfg_.idle_in_transaction_timeout.count() > 0) at = {now + cfg_.idle_in_transaction_timeout, Timeout::IdleInTransaction};
    if (cfg_.transaction_timeout.count() > 0) {
      auto t = txn_started_ + cfg_.transaction_timeout;
      if (at.second == Timeout::None || t < at.first) at = {t, Timeout::Transaction};
    }
    return at;
  }

  void close() noexcept {
    close_cursors();  // a hold cursor releases its snapshot with the session
    if (txn_) txn_->rollback();
    txn_.reset();
    savepoints_.clear();
    if (implicit_) implicit_->rollback();
    implicit_.reset();
    portals_.clear();
    queue_.clear();
    waiting_for_lookahead_ = false;
    ended_ = true;
    if (key_pid_ != 0 && cfg_.cancels != nullptr) cfg_.cancels->remove(key_pid_);  // before cancel_ goes
    key_pid_ = 0;
  }

  [[nodiscard]] auto output() const noexcept -> std::string_view { return out_.data(); }
  void clear_output() noexcept { out_.clear(); }
  [[nodiscard]] auto take_output() noexcept -> std::string { return out_.take(); }

private:
  void flush() {
    if (on_flush_ && out_.size() > 0) {
      on_flush_(out_.data());
      out_.clear();
    }
  }

  // ------------------------------------------------------------ replies

  void send_fields(char type, const char* severity, std::string_view state, std::string_view message,
                   std::int32_t position, std::string_view detail = {}, std::string_view hint = {},
                   std::string_view context = {}) {
    put_error_fields(out_, type, {severity, state, message, position, detail, hint, context});
  }

  void error(std::string_view state, std::string_view message, std::int32_t position = 0) {
    send_fields('E', "ERROR", state, message, position);
  }
  void warning(std::string_view state, std::string_view message) { send_fields('N', "WARNING", state, message, 0); }

  // A statement's notices (Rows::notices), each a NoticeResponse before its
  // CommandComplete, as PostgreSQL sends them.
  void notices(const Rows& rows) {
    for (const auto& n : rows.notices) send_fields('N', "NOTICE", n.sqlstate, n.message, 0, n.detail);
  }

  // The session ends after it: nothing more is read or run, and any open
  // transaction is rolled back.
  void fatal(std::string_view state, std::string_view message, std::string_view detail = {},
             std::string_view hint = {}) {
    fatal_sent_ = true;
    send_fields('E', "FATAL", state, message, 0, detail, hint);
    close();
  }


  // The exception in flight as an ErrorResponse. `text` is the statement an
  // ast::SqlError's position is into.
  void report(std::string_view text) {
    try {
      throw;
    } catch (const SessionError& e) {
      send_fields('E', "ERROR", e.sqlstate(), e.what(), 0, {}, e.hint());
    } catch (const TextError& e) {
      if (past_txn_deadline(e.sqlstate())) return;
      send_fields('E', "ERROR", e.sqlstate(), e.what(), 0, e.detail(), {}, e.context());
    } catch (const ProtocolError& e) {
      error("08P01", e.what());
    } catch (const ast::SqlError& e) {
      if (past_txn_deadline(sqlstate(e))) return;
      send_fields('E', "ERROR", sqlstate(e), e.what(), e.pos() < 0 ? 0 : char_position(text, e.pos()), e.detail(), e.hint(),
                  e.context());
    } catch (const std::exception& e) {
      if (past_txn_deadline(sqlstate(e))) return;
      send_fields('E', "ERROR", sqlstate(e), e.what(), 0, error_detail(e), error_hint(e), error_context(e));
    }
  }

  // A statement stopped by its transaction's deadline ends the session, as
  // PostgreSQL's transaction_timeout does; otherwise 57014 is a cancel or
  // the statement timeout, and the session goes on.
  auto past_txn_deadline(std::string_view state) -> bool {
    if (state != "57014" || !txn_deadline_passed()) return false;
    fatal("25P04", "terminating connection due to transaction timeout");
    return true;
  }

  // The open block's transaction, of the session's user: its level, and its
  // READ ONLY when BEGIN or the defaults set it.
  [[nodiscard]] auto txn_options() const -> TransactionOptions {
    TransactionOptions o;
    o.user = user_;
    o.isolation = api_isolation(isolation_);
    o.read_only = read_only_;
    return o;
  }

  // A transaction of its own, for a statement outside a block: the defaults'
  // level and READ ONLY.
  [[nodiscard]] auto autocommit_options() const -> TransactionOptions {
    TransactionOptions o;
    o.user = user_;
    o.isolation = api_isolation(defaults_.isolation.value());
    o.read_only = defaults_.read_only.value();
    return o;
  }

  // A statement outside a block, as its own transaction at the default
  // level. With default_transaction_read_only on, it runs in a read-only
  // transaction of its own, whose runtime refuses a write with 25006 as
  // PostgreSQL does; a read-only transaction never conflicts, so it needs
  // no retry.
  auto autocommit_execute(const std::string& sql, const ResultCheck& check, const std::vector<Value>& params,
                          const ExecutionOptions& opts) -> Rows {
    if (!defaults_.read_only.value()) return db_.execute(sql, check, params, opts);
    auto t = db_.begin(autocommit_options());
    auto rows = t.execute(sql, check, params, opts);
    (void)t.commit();
    return rows;
  }

  // default_text_search_config, unqualified.
  [[nodiscard]] auto text_search_config() const -> std::string_view { return tsearch::config_name(defaults_.text_search_config.value()); }

  // The options a statement runs with: the session's cancel flag (cleared
  // when its command's first message was taken, step()), and the earlier of
  // the statement's and its transaction's deadlines. A statement outside a
  // block is its own transaction.
  auto run_options() -> ExecutionOptions {
    auto now = std::chrono::steady_clock::now();
    ExecutionOptions opts{.deadline = {},
                          .cancel = &cancel_,
                          .user = user_,
                          .isolation = api_isolation(defaults_.isolation.value()),
                          .check_foreign_keys = defaults_.replication_role.value() != "replica",
                          .result_formats = result_formats_,
                          .text_search_config = text_search_config()};
    txn_deadline_ = {};
    if (cfg_.statement_timeout.count() > 0) opts.deadline = now + cfg_.statement_timeout;
    if (cfg_.transaction_timeout.count() > 0) {
      txn_deadline_ = (in_block_ || implicit_ ? txn_started_ : now) + cfg_.transaction_timeout;
      if (opts.deadline == std::chrono::steady_clock::time_point{} || txn_deadline_ < opts.deadline) {
        opts.deadline = txn_deadline_;
      }
    }
    return opts;
  }

  [[nodiscard]] auto txn_deadline_passed() const -> bool {
    return txn_deadline_ != std::chrono::steady_clock::time_point{} && std::chrono::steady_clock::now() >= txn_deadline_;
  }

  void ready() {
    out_.begin('Z');
    out_.raw(status());
    out_.end();
    after_ready_ = true;
  }


  // The result formats of the portal a Describe or Execute is answering,
  // for as long as it answers; a simple Query's rows are text.
  struct FormatScope {
    Session& s;
    FormatScope(Session& session, const std::vector<std::int16_t>& formats) : s{session} { s.result_formats_ = formats; }
    FormatScope(const FormatScope&) = delete;
    FormatScope& operator=(const FormatScope&) = delete;
    ~FormatScope() { s.result_formats_.clear(); }
  };

  // More than one format code must name every column (PortalSetResultFormat).
  static void check_result_format_count(std::size_t formats, std::size_t columns) {
    if (formats > 1 && formats != columns) {
      throw SessionError("bind message has " + std::to_string(formats) + " result formats but query has " +
                             std::to_string(columns) + " columns",
                         "08P01");
    }
  }

  // Column i's format: the portal's being described or run, else text.
  [[nodiscard]] auto result_format(std::size_t i, std::size_t columns) const -> std::int16_t {
    if (result_formats_.empty()) return 0;
    if (result_formats_.size() == 1) return result_formats_.front();
    check_result_format_count(result_formats_.size(), columns);
    return result_formats_[i];
  }

  void row_description(const std::vector<ResultColumn>& cols) {
    if (!cols.empty()) (void)result_format(0, cols.size());  // the count, checked before any output
    out_.begin('T');
    out_.i16(static_cast<std::int16_t>(cols.size()));
    for (std::size_t i = 0; i < cols.size(); ++i) {
      const auto& c = cols[i];
      auto t = type_info(c.type);
      out_.cstr(c.name);
      out_.i32(0);
      out_.i16(0);
      out_.i32(t.oid);
      out_.i16(t.length);
      out_.i32(t.modifier);
      out_.i16(result_format(i, cols.size()));
    }
    out_.end();
  }

  void no_data() {
    out_.begin('n');
    out_.end();
  }

  void data_rows(const Rows& r) {
    if (!r.rows.empty()) (void)result_format(0, r.types.size());  // the count, checked before any output
    std::vector<std::optional<std::string>> values;
    for (const auto& row : r.rows) {
      values.clear();
      for (std::size_t i = 0; i < row.size(); ++i) {
        if (std::holds_alternative<std::monostate>(row[i])) {
          values.emplace_back();
        } else {
          values.emplace_back(result_format(i, row.size()) == 1 ? to_binary(row[i], r.types.at(i)) : to_text(row[i], r.types.at(i)));
        }
      }
      // Begun once nothing more can fail: after a message cut short the
      // client could read none.
      out_.begin('D');
      out_.i16(static_cast<std::int16_t>(row.size()));
      for (const auto& v : values) {
        out_.i32(v ? static_cast<std::int32_t>(v->size()) : -1);
        if (v) out_.bytes(*v);
      }
      out_.end();
      if (out_.size() > kFlushAt) flush();
    }
  }

  void complete(std::string_view tag) {
    out_.begin('C');
    out_.cstr(tag);
    out_.end();
  }

  void simple_reply(char type) {
    out_.begin(type);
    out_.end();
  }

  // ------------------------------------------------------------ startup

  // Handles one startup packet; true when startup reached ReadyForQuery.
  auto startup_packet(std::string_view raw) -> bool {
    try {
      Body body{raw};
      auto code = body.i32();
      if (code == kSslRequest || code == kGssEncRequest) {
        out_.raw('N');  // no encryption: the client goes on in plaintext on this connection
        flush();
        return false;
      }
      if (code == kCancelRequest) {
        // Its own connection, as the protocol sends it: no reply either way.
        auto pid = body.i32();
        auto secret = body.i32();
        if (cfg_.cancels != nullptr) cfg_.cancels->cancel(pid, secret);
        close();
        return false;
      }
      if ((code >> 16) != 3) {
        fatal("0A000", "unsupported frontend protocol " + std::to_string(code >> 16) + "." +
                           std::to_string(code & 0xFFFF) + ": server supports 3.0");
        return false;
      }
      if (cancel_only_) {
        fatal("53300", "sorry, too many clients already");
        return false;
      }
      return parameters(body, code & 0xFFFF);
    } catch (const ProtocolError& e) {
      fatal("08P01", e.what());
      return false;
    }
  }

  // A PostgreSQL setting startup reads (docs/server_design.md, *Startup*):
  // nullopt when the value is taken, else the refusal.
  auto startup_setting(std::string_view name, std::string_view value) -> std::optional<StartupRefusal> {
    const auto key = lower(name);
    if (key == "datestyle") return check_datestyle(name, value);
    if (key == "timezone") return check_timezone(value);
    if (key == "intervalstyle") return check_intervalstyle(name, value);
    if (key != "extra_float_digits") throw std::logic_error("not a startup setting: " + key);
    auto checked = check_extra_float_digits(name, value);
    if (auto* refusal = std::get_if<StartupRefusal>(&checked)) return std::move(*refusal);
    extra_float_digits_ = std::get<int>(checked);
    return std::nullopt;
  }

  auto parameters(Body& body, std::int32_t minor) -> bool {
    std::optional<std::string> user;
    std::optional<std::string> database;
    std::vector<std::string> unknown_options;
    for (;;) {
      auto name = body.cstr();
      if (name.empty()) break;
      auto value = body.cstr();
      if (name == "user") {
        user = std::string{value};
      } else if (name == "database") {
        database = std::string{value};
      } else if (name == "application_name") {
        application_name_ = std::string{value};
      } else if (name == "client_encoding") {
        auto encoding = client_encoding(value);
        if (!encoding) {
          fatal("22023", "client_encoding \"" + std::string{value} + "\" is not supported: the server speaks UTF8");
          return false;
        }
        encoding_ = std::string{*encoding};
      } else if (startup_settings_read(name)) {
        if (auto refusal = startup_setting(name, value)) {
          fatal(refusal->sqlstate, refusal->message, refusal->detail, refusal->hint);
          return false;
        }
      } else if (name == "options") {
        if (!value.empty()) {
          fatal("0A000", "startup options are not supported");
          return false;
        }
      } else if (name.starts_with("_pq_.")) {
        unknown_options.emplace_back(name);
      } else {
        fatal("42704", "unrecognized configuration parameter \"" + std::string{name} + "\"");
        return false;
      }
    }
    if (!user || user->empty()) {
      fatal("28000", "no PostgreSQL user name specified in startup packet");
      return false;
    }
    auto db_name = database && !database->empty() ? *database : *user;
    if (db_name != cfg_.database) {
      fatal("3D000", "database \"" + db_name + "\" does not exist");
      return false;
    }
    if (minor > 0 || !unknown_options.empty()) {
      out_.begin('v');
      out_.i32(kProtocol30 & 0xFFFF);
      out_.i32(static_cast<std::int32_t>(unknown_options.size()));
      for (const auto& o : unknown_options) out_.cstr(o);
      out_.end();
    }
    out_.begin('R');  // AuthenticationOk: trust, the MVP's only method
    out_.i32(0);
    out_.end();
    auto status = [&](std::string_view k, std::string_view v) {
      out_.begin('S');
      out_.cstr(k);
      out_.cstr(v);
      out_.end();
    };
    status("server_version", kServerVersion);
    status("server_encoding", "UTF8");
    status("client_encoding", encoding_);
    status("DateStyle", kDateStyle);
    status("IntervalStyle", kIntervalStyle);
    status("TimeZone", kTimeZone);
    status("integer_datetimes", "on");
    status("standard_conforming_strings", "on");
    status("is_superuser", "off");
    status("session_authorization", *user);
    user_ = *user;
    status("application_name", application_name_);
    if (cfg_.cancels != nullptr) {
      auto key = cfg_.cancels->add(cancel_);
      key_pid_ = key.pid;
      out_.begin('K');  // BackendKeyData: what a CancelRequest names
      out_.i32(key.pid);
      out_.i32(key.secret);
      out_.end();
    }
    ready();
    return true;
  }

  // ------------------------------------------------------------ the block

  // I outside an explicit block, T inside one, E inside one that failed. An
  // implicit block reports I: Sync always returns there.
  [[nodiscard]] auto status() const -> char { return !in_block_ ? 'I' : failed_ ? 'E' : 'T'; }

  // An error inside a block: an explicit one fails (E) until COMMIT or
  // ROLLBACK, whatever raised it; an implicit one is rolled back.
  // The explicit block's transaction is aborted, not ended: with
  // savepoints it keeps its snapshot for a ROLLBACK TO.
  void fail_block() noexcept {
    if (in_block_) {
      if (txn_) txn_->fail();
      failed_ = true;
    }
    if (implicit_) {
      implicit_->rollback();
      implicit_.reset();
      defaults_ = defaults_at_begin_;  // its SETs are rolled back with it
    }
  }

  void refuse_if_failed() const {
    if (in_block_ && failed_) {
      throw SessionError("current transaction is aborted, commands ignored until end of transaction block", "25P02");
    }
  }

  // As PostgreSQL: in a failed block a syntax error reports that, and any
  // other statement is 25P02, before it is analysed or bound.
  void refuse_sql_if_failed(const std::string& sql) const {
    if (in_block_ && failed_) ast::check_syntax(sql);
    refuse_if_failed();
  }

  // A transaction ended: its portals go with it, as in PostgreSQL, and so do
  // its cursors but the hold cursors that its commit kept. A hold cursor its
  // rollback dropped is closed already: it is forgotten here or when next named.
  void end_transaction() noexcept {
    portals_.clear();
    std::erase_if(cursors_, [](auto& entry) {
      auto& c = entry.second;
      if (!c.hold) c.cursor.close();
      return !c.hold || !c.cursor.is_open();
    });
  }

  // Forgets the cursors a rollback or abort closed. A cursor whose own
  // fetch failed is kept, for 55000, until it is closed or the block ends.
  void forget_closed_cursors() noexcept {
    std::erase_if(cursors_, [](const auto& entry) {
      const auto& c = entry.second.cursor;
      return !c.is_open() && !c.is_failed();
    });
  }

  // The session's end, by a disconnect, Terminate or the server's shutdown:
  // a hold cursor releases its snapshot with it.
  void close_cursors() noexcept {
    for (auto& [name, c] : cursors_) c.cursor.close();
    cursors_.clear();
  }

  // The newest of the block's savepoints named `name`, if any: the
  // transaction's own list decides, and reports 3B001, when there is none.
  [[nodiscard]] auto find_savepoint(const std::string& name) const -> std::optional<std::size_t> {
    for (auto i = savepoints_.size(); i > 0; --i) {
      if (savepoints_[i - 1].name == name) return i - 1;
    }
    return std::nullopt;
  }

  // SAVEPOINT, ROLLBACK TO and RELEASE are for an explicit block, as in PostgreSQL.
  void require_block(const char* what) const {
    if (!in_block_) throw SessionError(std::string{what} + " can only be used in transaction blocks", "25P01");
  }

  // BEGIN, COMMIT, ROLLBACK, SET TRANSACTION, SET SESSION CHARACTERISTICS, a
  // SET or RESET of a parameter, SET client_encoding, SAVEPOINT, ROLLBACK TO
  // or RELEASE; returns the command tag.
  // Ending a block drops every portal: a caller holds none across it.
  auto run_control(Control c, const std::string& encoding, const TransactionModes& modes, const std::string& savepoint,
                   const std::optional<ast::VariableStatement>& variable) -> std::string {
    switch (c) {
      case Control::Savepoint:
        refuse_if_failed();
        require_block("SAVEPOINT");
        txn_->savepoint(savepoint);
        savepoints_.push_back({savepoint, read_only_, defaults_});
        return "SAVEPOINT";
      case Control::Release: {
        refuse_if_failed();
        require_block("RELEASE SAVEPOINT");
        txn_->release(savepoint);  // 3B001 for a name it has not
        auto k = find_savepoint(savepoint).value_or(0);
        // PostgreSQL ends each released subtransaction, which restores its read-only mode.
        read_only_ = savepoints_.at(k).read_only;
        savepoints_.erase(savepoints_.begin() + static_cast<std::ptrdiff_t>(k), savepoints_.end());
        // PostgreSQL hands a released subtransaction's portals to its parent.
        for (auto& [n, portal] : portals_) portal.savepoints = std::min(portal.savepoints, savepoints_.size());
        return "RELEASE";
      }
      case Control::RollbackTo: {
        require_block("ROLLBACK TO SAVEPOINT");  // in a failed block too: this is what ends the failure
        // A BEGIN the engine refused leaves a failed block with no
        // transaction, and so no savepoint.
        if (!txn_) throw SessionError("savepoint \"" + savepoint + "\" does not exist", "3B001");
        txn_->rollback_to(savepoint);
        auto k = find_savepoint(savepoint).value_or(0);
        read_only_ = savepoints_.at(k).read_only;
        defaults_ = savepoints_.at(k).defaults;  // a SET since the savepoint is undone, as PostgreSQL's
        savepoints_.erase(savepoints_.begin() + static_cast<std::ptrdiff_t>(k + 1), savepoints_.end());
        // As PostgreSQL's AtSubAbort_Portals: the portals bound since the savepoint go.
        std::erase_if(portals_, [&](const auto& e) { return e.second.savepoints > k; });
        failed_ = false;
        forget_closed_cursors();
        return "ROLLBACK";
      }
      case Control::Begin:
        if (in_block_) {
          refuse_if_failed();
          warning("25001", "there is already a transaction in progress");
          set_modes(modes);  // PostgreSQL sets them as SET TRANSACTION would
          return "BEGIN";
        }
        if (implicit_) {
          // BEGIN inside an implicit block makes it explicit. Its modes are
          // checked first: the block has run a statement, and a refusal
          // rolls the implicit block back, as in PostgreSQL.
          set_modes(modes);
          txn_ = std::move(implicit_);
          implicit_.reset();
          savepoints_.clear();
          in_block_ = true;
          failed_ = false;
          return "BEGIN";
        }
        start_modes();
        if (modes.isolation) isolation_ = *modes.isolation;
        if (modes.read_only) read_only_ = *modes.read_only;
        if (modes.deferrable) deferrable_ = *modes.deferrable;
        defaults_at_begin_ = defaults_;
        txn_started_ = std::chrono::steady_clock::now();
        savepoints_.clear();
        in_block_ = true;
        failed_ = false;
        // The block's level and READ ONLY reach the transaction. A refusal
        // (SERIALIZABLE on a follower, 0A000) fails the block, as
        // PostgreSQL's BEGIN does.
        txn_.emplace(db_.begin(txn_options()));
        return "BEGIN";
      case Control::Commit: {
        end_transaction();
        savepoints_.clear();
        std::optional<Transaction> t;
        if (in_block_) {
          in_block_ = false;
          if (std::exchange(failed_, false)) {
            txn_.reset();
            defaults_ = defaults_at_begin_;
            return "ROLLBACK";  // COMMIT of a failed block rolls it back
          }
          t = std::move(txn_);
          txn_.reset();
        } else if (implicit_) {
          t = std::move(implicit_);
          implicit_.reset();
        } else {
          warning("25P01", "there is no transaction in progress");
          return "COMMIT";
        }
        return commit_block(*t) ? "COMMIT" : "ROLLBACK";
      }
      case Control::SetTransaction:
        refuse_if_failed();
        // An extended-query pipeline's implicit block is no transaction
        // block to PostgreSQL either: it warns, and still sets the modes.
        if (!in_block_) warning("25P01", "SET TRANSACTION can only be used in transaction blocks");
        if (in_some_block()) set_modes(modes);
        return "SET";
      case Control::SetCharacteristics:
        refuse_if_failed();
        // Each mode sets its default, transactionally, as a SET of it does.
        if (modes.isolation) defaults_.isolation.set(*modes.isolation);
        if (modes.read_only) defaults_.read_only.set(*modes.read_only);
        if (modes.deferrable) defaults_.deferrable.set(*modes.deferrable);
        return "SET";
      case Control::SetVariable:
        refuse_if_failed();
        return set_variable(*variable);
      case Control::SetEncoding:
        refuse_if_failed();
        encoding_ = encoding;
        out_.begin('S');
        out_.cstr("client_encoding");
        out_.cstr(encoding_);
        out_.end();
        return "SET";
      case Control::Rollback:
        end_transaction();
        savepoints_.clear();
        if (in_block_) {
          if (txn_) txn_->rollback();
          txn_.reset();
          in_block_ = false;
          failed_ = false;
          defaults_ = defaults_at_begin_;
        } else if (implicit_) {
          implicit_->rollback();
          implicit_.reset();
          defaults_ = defaults_at_begin_;
        } else {
          warning("25P01", "there is no transaction in progress");
        }
        return "ROLLBACK";
    }
    return {};
  }

  // Commits a block's transaction, explicit or implicit. The block's SET
  // LOCALs end with it; its SETs stay only if it committed, as PostgreSQL's
  // parameters do.
  auto commit_block(Transaction& t) -> bool {
    auto committed = false;
    try {
      committed = t.commit() == CommitOutcome::Committed;
    } catch (...) {
      defaults_ = defaults_at_begin_;
      throw;
    }
    if (committed) {
      defaults_.end_block();
    } else {
      defaults_ = defaults_at_begin_;
    }
    return committed;
  }

  // The modes of SET TRANSACTION, or of BEGIN in a block, each checked as
  // PostgreSQL checks it, in the order written.
  void set_modes(const TransactionModes& modes) {
    for (const auto& m : modes.order) {
      switch (m.mode) {
        case TransactionModes::Mode::Isolation: set_isolation(m.level); break;
        case TransactionModes::Mode::ReadOnly: set_read_only(m.on); break;
        case TransactionModes::Mode::Deferrable: set_deferrable(m.on); break;
      }
    }
  }

  // As PostgreSQL's check_transaction_isolation: only a change of level is
  // refused, after a query first, then in a subtransaction. The level
  // reaches the open block's transaction, which refuses SERIALIZABLE on a
  // follower.
  void set_isolation(IsolationLevel level) {
    if (level == isolation_) return;
    if (block_used_) throw SessionError("SET TRANSACTION ISOLATION LEVEL must be called before any query", "25001");
    if (!savepoints_.empty()) {
      throw SessionError("SET TRANSACTION ISOLATION LEVEL must not be called in a subtransaction", "25001");
    }
    if (auto* b = block()) b->set_isolation(api_isolation(level));
    isolation_ = level;
  }

  // As PostgreSQL's check_transaction_read_only: READ WRITE in a read-only
  // block is refused in a subtransaction first, then after a query. READ
  // ONLY set before the block's first query, with no savepoint open, reaches
  // the transaction (docs/transaction_design.md, *Choosing the level*); set
  // later, the session enforces it, and RELEASE and ROLLBACK TO restore it.
  void set_read_only(bool read_only) {
    if (!read_only && read_only_ && !savepoints_.empty()) {
      throw SessionError("cannot set transaction read-write mode inside a read-only transaction", "25001");
    }
    if (!read_only && read_only_ && block_used_) {
      throw SessionError("transaction read-write mode must be set before any query", "25001");
    }
    auto* b = block();
    if (b != nullptr && !block_used_ && savepoints_.empty() && b->read_only() != read_only) {
      try {
        b->set_read_only(read_only);
      } catch (const ast::SqlError& e) {
        // READ ONLY after what the transaction counts as a query (a Parse
        // that pinned its catalog): the session enforces it instead.
        if (!read_only || sqlstate(e) != "25001") throw;
      }
    }
    read_only_ = read_only;
  }

  // As PostgreSQL's check_transaction_deferrable: in a subtransaction first,
  // then after a query, even when the value is unchanged. DEFERRABLE never
  // waits: a read-only SERIALIZABLE transaction records nothing and never
  // fails (docs/transaction_design.md, *Read-only serializable transactions*).
  void set_deferrable(bool deferrable) {
    if (!savepoints_.empty()) {
      throw SessionError("SET TRANSACTION [NOT] DEFERRABLE cannot be called within a subtransaction", "25001");
    }
    if (block_used_) throw SessionError("SET TRANSACTION [NOT] DEFERRABLE must be called before any query", "25001");
    deferrable_ = deferrable;
  }

  [[nodiscard]] auto in_some_block() const -> bool { return in_block_ || implicit_.has_value(); }

  // SET, SET TO DEFAULT, RESET and RESET ALL of the parameters the session
  // keeps (docs/server_design.md, *Run-time parameters*); returns the tag.
  auto set_variable(const ast::VariableStatement& v) -> std::string {
    using Kind = ast::VariableStatement::Kind;
    if (v.kind == Kind::ResetAll) {
      defaults_.isolation.set(IsolationLevel::ReadCommitted);
      defaults_.read_only.set(false);
      defaults_.deferrable.set(false);
      defaults_.replication_role.set("origin");
      defaults_.text_search_config.set(tsearch::default_config());
      return "RESET";
    }
    const auto tag = v.kind == Kind::Reset ? "RESET" : "SET";
    const auto block = in_some_block();
    // PostgreSQL warns of a SET LOCAL outside an explicit block before it
    // reads the value; in an implicit block it still lasts to the block's end.
    if (v.local && !in_block_) warning("25P01", "SET LOCAL can only be used in transaction blocks");
    const auto given = v.kind == Kind::Set;
    const auto key = parameter_key(v.name);
    if (key == kTransactionIsolation || key == kTransactionReadOnly || key == kTransactionDeferrable) {
      if (!given) throw SessionError("parameter \"" + v.name + "\" cannot be reset", "0A000");
      const auto& value = one_value(v);
      // Outside a block the value is read and changes nothing, as in PostgreSQL.
      if (key == kTransactionIsolation) {
        auto level = isolation_value(v.name, value);
        if (block) set_isolation(level);
      } else if (key == kTransactionReadOnly) {
        auto on = bool_value(v.name, value);
        if (block) set_read_only(on);
      } else {
        auto on = bool_value(v.name, value);
        if (block) set_deferrable(on);
      }
      return tag;
    }
    auto apply = [&](auto& setting, auto value) {
      if (!v.local) {
        setting.set(value);
      } else if (block) {
        setting.local = value;
      }
    };
    if (key == kDefaultIsolation) {
      apply(defaults_.isolation, given ? isolation_value(v.name, one_value(v)) : IsolationLevel::ReadCommitted);
    } else if (key == kDefaultReadOnly) {
      apply(defaults_.read_only, given && bool_value(v.name, one_value(v)));
    } else if (key == kReplicationRole) {
      apply(defaults_.replication_role, given ? replication_role_value(v.name, one_value(v)) : std::string_view{"origin"});
    } else if (key == kTextSearchConfig) {
      apply(defaults_.text_search_config, given ? text_search_config_value(v.name, one_value(v)) : tsearch::default_config());
    } else {
      apply(defaults_.deferrable, given && bool_value(v.name, one_value(v)));
    }
    return tag;
  }

  // SHOW of a parameter the session keeps: a row of its value, as text,
  // under its name. In a block the transaction modes are the block's;
  // outside one, the defaults a block would start with.
  void reply_show(const ast::VariableStatement& v, bool describe_it) {
    refuse_if_failed();
    const auto block = in_some_block();
    const auto key = parameter_key(v.name);
    auto on_off = [](bool b) -> std::string { return b ? "on" : "off"; };
    std::string value;
    if (key == kTransactionIsolation) {
      value = isolation_name(block ? isolation_ : defaults_.isolation.value());
    } else if (key == kTransactionReadOnly) {
      value = on_off(block ? read_only_ : defaults_.read_only.value());
    } else if (key == kTransactionDeferrable) {
      value = on_off(block ? deferrable_ : defaults_.deferrable.value());
    } else if (key == kDefaultIsolation) {
      value = isolation_name(defaults_.isolation.value());
    } else if (key == kDefaultReadOnly) {
      value = on_off(defaults_.read_only.value());
    } else if (key == kDefaultDeferrable) {
      value = on_off(defaults_.deferrable.value());
    } else if (key == kReplicationRole) {
      value = std::string{defaults_.replication_role.value()};
    } else if (key == kTextSearchConfig) {
      value = "pg_catalog." + std::string{text_search_config()};
    } else if (key == "client_encoding") {
      value = encoding_;
    } else {
      value = fixed_value(key);
    }
    if (describe_it) row_description(show_columns(v));
    Rows rows{.columns = {column_name(key)}, .types = {SqlType{SqlKind::Text}}};
    auto bytes = std::as_bytes(std::span{value});
    rows.rows.push_back({Bytes(bytes.begin(), bytes.end())});
    data_rows(rows);
    complete("SHOW");
  }

  static auto show_columns(const ast::VariableStatement& v) -> std::vector<ResultColumn> {
    return {{column_name(parameter_key(v.name)), SqlType{SqlKind::Text}}};
  }

  // SHOW's column: the parameter's own spelling, as PostgreSQL names it.
  static auto column_name(const std::string& key) -> std::string {
    const auto* fixed = fixed_setting(key);
    return fixed != nullptr ? std::string{fixed->spelling} : key;
  }

  // A fixed setting's value: the table's, or the session's.
  [[nodiscard]] auto fixed_value(const std::string& key) const -> std::string {
    const auto* fixed = fixed_setting(key);
    if (fixed == nullptr) throw std::logic_error("SHOW of a setting the session does not keep: " + key);
    if (fixed->value) return std::string{*fixed->value};
    if (key == "extra_float_digits") return std::to_string(extra_float_digits_);
    if (key == "application_name") return application_name_;
    throw std::logic_error("a fixed setting with no value: " + key);
  }

  // ------------------------------------------------------------ cursors

  // What a DECLARE refuses before its query is read, in PostgreSQL's order: a
  // failed block, then a statement outside a block.
  void check_declare(const ast::DeclareCursor& d) const {
    refuse_if_failed();
    // Outside a block it is a hold cursor (a known difference: PostgreSQL says 25P01).
    if (d.hold && d.for_update) {
      throw SessionError("DECLARE CURSOR WITH HOLD ... FOR UPDATE is not supported", "0A000");
    }
    if (d.scroll == ast::DeclareCursor::Scroll::Scroll && d.for_update) {
      throw SessionError("DECLARE SCROLL CURSOR ... FOR UPDATE is not supported", "0A000");
    }
    if (d.binary) throw SessionError("DECLARE BINARY CURSOR is not supported", "0A000");
  }

  // The open block's transaction, explicit or implicit; null outside one.
  auto block() -> Transaction* {
    if (in_block_ && txn_) return &*txn_;
    if (implicit_) return &*implicit_;
    return nullptr;
  }

  // The record of a text run by itself: bound against the block's catalog in
  // a block, the live one outside (docs/server_design.md, *A session*).
  auto describe_text(const std::string& sql) -> StatementRecord {
    auto* b = block();
    return b != nullptr ? b->refit(sql, ResultCheck::none()) : db_.refit(sql, ResultCheck::none());
  }

  // A Parsed statement checked where it runs, against the record Parse
  // fixed. For a portal Bind makes in a block, what its plan reads, for the
  // portal to hold.
  enum class Use { Describe, Bind };
  auto refit_given(const Prepared& p, Use use) -> std::shared_ptr<const PortalReads> {
    if (!p.record || p.kind != Classified::Kind::Sql) return nullptr;
    const auto check = ResultCheck::given(*p.record);
    auto* b = block();
    if (b != nullptr && use == Use::Bind) return b->bind_portal(p.sql, check).second;
    if (b != nullptr) {
      (void)b->refit(p.sql, check);
    } else {
      (void)db_.refit(p.sql, check);
    }
    return nullptr;
  }

  // The record of a cursor statement's query: a DECLARE's, else none.
  auto prepare_cursor(const ast::CursorStatement& c) -> std::optional<StatementRecord> {
    const auto* d = std::get_if<ast::DeclareCursor>(&c);
    if (d == nullptr) return std::nullopt;
    check_declare(*d);
    auto record = describe_text(d->query);
    if (record.ddl || record.command != Command::Select) throw SessionError("a cursor needs a SELECT", "42601");
    return record;
  }

  // A cursor whose fetch failed cannot be run (55000) but can be closed: `to_close`.
  auto find_cursor(const std::string& name, bool to_close = false) -> SessionCursor& {
    forget_closed_cursors();
    auto it = cursors_.find(name);
    if (it == cursors_.end()) throw SessionError("cursor \"" + name + "\" does not exist", "34000");
    if (!to_close && it->second.cursor.is_failed()) throw SessionError("portal \"" + name + "\" cannot be run", "55000");
    return it->second;
  }

  // The cursor a DECLARE opens: in the block's transaction, or, outside one,
  // in a transaction of its own that commits at once. Outside a block it is
  // always a hold cursor, taken on the snapshot of that moment.
  // A DECLARE runs its query by text.
  auto declare_cursor(const ast::DeclareCursor& d, const std::vector<Value>& params) -> Cursor {
    auto kind = d.hold || !in_block_ ? Holdability::Hold : Holdability::Plain;
    auto scrolling = d.scroll == ast::DeclareCursor::Scroll::NoScroll ? Scrolling::ForwardOnly : Scrolling::Any;
    const auto none = ResultCheck::none();
    if (in_block_) return txn_->open_cursor(d.query, none, params, kind, scrolling, text_search_config());
    if (implicit_) return implicit_->open_cursor(d.query, none, params, kind, scrolling, text_search_config());
    // Its own transaction writes nothing but a FOR UPDATE's guards, so it is
    // read-only otherwise: a hold cursor at SERIALIZABLE is taken then.
    auto o = autocommit_options();
    o.read_only = o.read_only || !d.for_update;
    auto t = db_.begin(o);
    auto cursor = t.open_cursor(d.query, none, params, kind, scrolling, text_search_config());
    (void)t.commit();
    return cursor;
  }

  // UPDATE or DELETE ... WHERE CURRENT OF c, on the row c stands on (docs/cursor_design.md,
  // *WHERE CURRENT OF*). Outside a block it is a statement of its own, as
  // every statement is; the cursor there is a hold cursor.
  auto run_positioned(const std::string& sql, const StatementRecord& record, const ResultCheck& check,
                      const std::vector<Value>& params, const ExecutionOptions& opts) -> Rows {
    const auto& name = record.current_of;
    auto& cursor = find_cursor(name);
    try {
      if (in_block_) return txn_->execute_current_of(sql, check, params, cursor.cursor, opts);
      if (implicit_) return implicit_->execute_current_of(sql, check, params, cursor.cursor, opts);
      auto t = db_.begin(autocommit_options());
      auto rows = t.execute_current_of(sql, check, params, cursor.cursor, opts);
      (void)t.commit();
      return rows;
    } catch (const CurrentOfRefused& e) {
      using Why = CurrentOfRefused::Why;
      auto what = e.why() == Why::NotOnRow  ? "is not positioned on a row"
                  : e.why() == Why::Held    ? "is held from a previous transaction"
                                            : "is not a simply updatable scan of table \"" + record.current_of_table + "\"";
      throw SessionError("cursor \"" + name + "\" " + what, "24000");
    }
  }

  static auto move_of(const ast::FetchCursor& f) -> CursorMove {
    using Direction = ast::FetchCursor::Direction;
    switch (f.direction) {
      case Direction::Forward: return {CursorMove::Kind::Forward, f.count};
      case Direction::Backward: return {CursorMove::Kind::Backward, f.count};
      case Direction::Absolute: return {CursorMove::Kind::Absolute, f.count};
      case Direction::Relative: return {CursorMove::Kind::Relative, f.count};
    }
    return {};
  }

  // DECLARE, FETCH, MOVE or CLOSE inside the block. A failure here fails the
  // block through the caller, which closes the cursors with the transaction.
  auto run_cursor(const ast::CursorStatement& c, const std::vector<Value>& params) -> CursorReply {
    refuse_if_failed();
    CursorReply out;
    if (const auto* d = std::get_if<ast::DeclareCursor>(&c)) {
      check_declare(*d);
      forget_closed_cursors();
      if (cursors_.contains(d->name) || portals_.contains(d->name)) {
        throw SessionError("cursor \"" + d->name + "\" already exists", "42P03");
      }
      enter_statement(Command::Select);
      cursors_.emplace(d->name, SessionCursor{declare_cursor(*d, params), d->hold || !in_block_});
      out.rows.notices = cursors_.at(d->name).cursor.describe().notices;
      out.tag = "DECLARE CURSOR";
    } else if (const auto* f = std::get_if<ast::FetchCursor>(&c)) {
      auto& cursor = find_cursor(f->name);
      try {
        out.rows = cursor.cursor.fetch(move_of(*f), run_options());
      } catch (const CursorForwardOnly& e) {
        throw SessionError(e.what(), "55000");
      }
      out.returns_rows = !f->move;
      out.tag = (f->move ? "MOVE " : "FETCH ") + std::to_string(out.rows.rows.size());
      if (f->move) out.rows.rows.clear();
    } else {
      const auto& x = std::get<ast::CloseCursor>(c);
      if (x.all) {
        for (auto& [name, sc] : cursors_) sc.cursor.close();
        cursors_.clear();
        out.tag = "CLOSE CURSOR ALL";
      } else {
        auto& cursor = find_cursor(x.name, true);
        cursor.cursor.close();
        cursors_.erase(x.name);
        out.tag = "CLOSE CURSOR";
      }
    }
    return out;
  }

  // The columns a FETCH of `name` would describe; none if there is no such cursor yet.
  auto cursor_columns(const std::string& name) -> std::optional<std::vector<ResultColumn>> {
    auto it = cursors_.find(name);
    if (it == cursors_.end() || !it->second.cursor.is_open()) return std::nullopt;
    return result_columns(it->second.cursor.describe());
  }

  static auto result_columns(const Rows& rows) -> std::vector<ResultColumn> {
    std::vector<ResultColumn> cols;
    for (std::size_t i = 0; i < rows.columns.size(); ++i) cols.push_back({rows.columns[i], rows.types.at(i)});
    return cols;
  }

  static auto stats_columns() -> std::vector<ResultColumn> {
    return {{"name", SqlType{SqlKind::Text}}, {"value", SqlType{SqlKind::BigInt}}};
  }

  // pg_stat_bytecask's rows, by name. Live values: no plan, snapshot or
  // transaction is involved, so a block's statements see them move.
  auto stats_rows() -> Rows {
    Rows out{.columns = {"name", "value"}, .types = {SqlType{SqlKind::Text}, SqlType{SqlKind::BigInt}}};
    for (const auto& [name, value] : db_.stats()) {
      auto bytes = std::as_bytes(std::span{name});
      out.rows.push_back({Bytes(bytes.begin(), bytes.end()), value});
    }
    return out;
  }

  void reply_stats(bool describe_it) {
    refuse_if_failed();
    auto rows = stats_rows();
    if (describe_it) row_description(stats_columns());
    data_rows(rows);
    complete(command_tag(Command::Select, rows));
  }

  // ------------------------------------------------------------ messages

  // A Query inside an extended block, before its Sync, joins the block's
  // implicit transaction, which commits when the Query ends, as in
  // PostgreSQL.
  void simple(Body& body) {
    portals_.erase("");  // as PostgreSQL's exec_simple_query, which takes the unnamed portal for itself
    try {
      auto text = std::string{body.cstr()};
      last_text_ = text;  // a cursor statement's parse error is a position into it
      auto c = classify(text, "0A000", "several statements in one query are not supported");
      switch (c.kind) {
        case Classified::Kind::Empty: simple_reply('I'); break;
        case Classified::Kind::Cursor: {
          auto record = prepare_cursor(*c.cursor);
          if (record && !record->params.empty()) throw SessionError("there is no parameter $1", "42P02");
          auto reply = run_cursor(*c.cursor, {});
          if (reply.returns_rows) {
            row_description(result_columns(reply.rows));
            data_rows(reply.rows);
          }
          notices(reply.rows);
          complete(reply.tag);
          break;
        }
        case Classified::Kind::Control: complete(run_control(c.control, c.encoding, c.modes, c.name, c.variable)); break;
        case Classified::Kind::Show: reply_show(*c.variable, true); break;
        case Classified::Kind::Stats: reply_stats(true); break;
        case Classified::Kind::Call: run_call(c); break;
        case Classified::Kind::Stat: {
          // xact_commit + xact_rollback, a numeric as PostgreSQL's sum of bigints is.
          auto counts = db_.transaction_counts();
          auto text = std::to_string(counts.committed + counts.rolled_back);
          Rows r;
          r.columns = {"sum"};
          r.types = {SqlType{SqlKind::Numeric}};
          r.rows.push_back({Value{Bytes(reinterpret_cast<const std::byte*>(text.data()),
                                        reinterpret_cast<const std::byte*>(text.data()) + text.size())}});
          row_description(result_columns(r));
          data_rows(r);
          complete("SELECT 1");
          break;
        }
        case Classified::Kind::Sql: {
          last_text_ = c.sql;
          refuse_sql_if_failed(c.sql);
          // By text, always (docs/server_design.md, *Simple query*): its
          // result is the columns its catalog gives, never 0A000.
          auto record = describe_text(c.sql);
          if (!record.params.empty()) throw SessionError("there is no parameter $1", "42P02");
          enter_statement(record.command);
          auto opts = run_options();
          const auto none = ResultCheck::none();
          auto rows = !record.current_of.empty() ? run_positioned(c.sql, record, none, {}, opts)
                      : in_block_                ? txn_->execute(c.sql, none, {}, opts)
                      : implicit_                ? implicit_->execute(c.sql, none, {}, opts)
                                                 : autocommit_execute(c.sql, none, {}, opts);
          if (returns_rows(record)) {
            std::vector<ResultColumn> cols;
            for (std::size_t i = 0; i < rows.columns.size(); ++i) cols.push_back({rows.columns[i], rows.types.at(i)});
            row_description(cols);
            data_rows(rows);
          }
          notices(rows);
          complete(command_tag(record.command, rows));
          break;
        }
      }
      if (implicit_) {
        auto t = std::move(*implicit_);
        implicit_.reset();
        (void)commit_block(t);
      }
    } catch (...) {
      report(last_text_);
      if (ended_) return;  // a transaction timeout's FATAL: no ReadyForQuery after it
      fail_block();
    }
    if (!in_block_) end_transaction();
    last_text_.clear();
    ready();
  }

  void sync() {
    skip_to_sync_ = false;
    if (implicit_) {
      // The block's statements commit together at Sync.
      auto t = std::move(*implicit_);
      implicit_.reset();
      try {
        (void)commit_block(t);
      } catch (...) {
        report({});
      }
    }
    if (!in_block_) end_transaction();  // outside BEGIN, Sync ends the block's transaction
    ready();
  }

  void extended(char type, Body& body) {
    switch (type) {
      case 'P': parse(body); break;
      case 'B': bind(body); break;
      case 'D': describe(body); break;
      case 'C': close_msg(body); break;
      default: break;
    }
  }

  void parse(Body& body) {
    auto name = std::string{body.cstr()};
    auto text = std::string{body.cstr()};
    auto n = body.i16();
    std::vector<std::int32_t> client_types;
    for (std::int16_t i = 0; i < n; ++i) client_types.push_back(body.i32());
    if (!name.empty() && statements_.contains(name)) {
      throw SessionError("prepared statement \"" + name + "\" already exists", "42P05");
    }
    last_text_ = text;
    auto c = classify(text, "42601", "cannot insert multiple commands into a prepared statement");
    if (c.kind == Classified::Kind::Call || c.kind == Classified::Kind::Stat) {
      throw SessionError("this statement runs as a simple Query, not as a prepared statement", "0A000");
    }
    Prepared p{c.kind,         c.control,   c.encoding,         c.modes, c.name, std::move(c.variable), {},
               std::nullopt, std::move(c.cursor), std::move(client_types)};
    if (c.kind == Classified::Kind::Stats) refuse_if_failed();
    if (c.kind == Classified::Kind::Cursor) {
      refuse_if_failed();
      p.record = prepare_cursor(*p.cursor);
      if (const auto* d = std::get_if<ast::DeclareCursor>(&*p.cursor)) p.sql = d->query;
    }
    if (c.kind == Classified::Kind::Sql) {
      last_text_ = c.sql;
      refuse_sql_if_failed(c.sql);
      // The record is fixed here: against the block's catalog in a block.
      p.sql = c.sql;
      p.record = describe_text(c.sql);
    }
    statements_[name] = p;
    simple_reply('1');
  }

  auto find_statement(const std::string& name) -> const Prepared& {
    auto it = statements_.find(name);
    if (it == statements_.end()) throw SessionError("prepared statement \"" + name + "\" does not exist", "26000");
    return it->second;
  }

  auto find_portal(const std::string& name) -> const Portal& {
    auto it = portals_.find(name);
    if (it == portals_.end()) throw SessionError("portal \"" + name + "\" does not exist", "34000");
    return it->second;
  }

  void bind(Body& body) {
    auto portal = std::string{body.cstr()};
    auto statement = std::string{body.cstr()};
    const auto& p = find_statement(statement);
    // Parameter formats: none (all text), one for all, or one each; checked
    // in PostgreSQL 17's exec_bind_message order.
    auto formats = body.i16();
    std::vector<std::int16_t> format_codes;
    for (std::int16_t i = 0; i < formats; ++i) format_codes.push_back(body.i16());
    auto reads = refit_given(p, Use::Bind);  // binds where it runs, with the types Parse fixed
    auto infos = p.record ? p.record->params : std::vector<ParamInfo>{};
    auto n = body.i16();
    if (format_codes.size() > 1 && std::ssize(format_codes) != n) {
      throw SessionError("bind message has " + std::to_string(format_codes.size()) + " parameter formats but " +
                             std::to_string(n) + " parameters",
                         "08P01");
    }
    if (n < 0 || static_cast<std::size_t>(n) != infos.size()) {
      throw SessionError("bind message supplies " + std::to_string(n) + " parameters, but prepared statement \"" +
                             statement + "\" requires " + std::to_string(infos.size()),
                         "08P01");
    }
    if (p.kind == Classified::Kind::Sql || p.kind == Classified::Kind::Cursor || p.kind == Classified::Kind::Stats) {
      refuse_if_failed();
    }
    Portal out{p, {}, std::move(reads), savepoints_.size()};
    for (std::int16_t i = 0; i < n; ++i) {
      const auto at = static_cast<std::size_t>(i);
      auto len = body.i32();
      // A NULL's format is checked too, as PostgreSQL checks it.
      const auto code = format_codes.empty() ? std::int16_t{0} : format_codes[format_codes.size() == 1 ? 0 : at];
      if (code != 0 && code != 1) throw SessionError("unsupported format code: " + std::to_string(code), "22023");
      if (len < 0) {
        out.params.emplace_back(std::monostate{});
        continue;
      }
      auto bytes = body.bytes(static_cast<std::size_t>(len));
      const auto client_type = at < p.client_types.size() ? p.client_types[at] : 0;
      out.params.push_back(code == 1 ? from_binary(bytes, infos[at], client_type) : from_text(bytes, infos[at], client_type));
    }
    // Result formats, checked as PostgreSQL 17's PortalSetResultFormat does:
    // codes here, their count against the columns once they are known.
    auto results = body.i16();
    for (std::int16_t i = 0; i < results; ++i) {
      const auto code = body.i16();
      if (code != 0 && code != 1) throw SessionError("unsupported format code: " + std::to_string(code), "22023");
      out.result_formats.push_back(code);
    }
    if (auto columns = result_column_count(p)) check_result_format_count(out.result_formats.size(), *columns);
    forget_closed_cursors();
    if (!portal.empty() && (portals_.contains(portal) || cursors_.contains(portal))) {
      throw SessionError("portal \"" + portal + "\" already exists", "42P03");
    }
    portals_[portal] = std::move(out);
    simple_reply('2');
  }

  // A SELECT, or a write with RETURNING: its rows are described and sent.
  static auto returns_rows(const StatementRecord& r) -> bool {
    return !r.ddl && (r.command == Command::Select || !r.columns.empty());
  }

  // How many columns a portal of p returns, known at Bind: none for a
  // statement that returns no rows (a DECLARE, MOVE or CLOSE among them,
  // whose format count PostgreSQL ignores), and none for a FETCH of a cursor
  // not open yet, which fails when it runs.
  auto result_column_count(const Prepared& p) -> std::optional<std::size_t> {
    if (p.kind == Classified::Kind::Stats) return stats_columns().size();
    if (p.kind == Classified::Kind::Show) return show_columns(*p.variable).size();
    if (p.kind == Classified::Kind::Cursor) {
      const auto* f = std::get_if<ast::FetchCursor>(&*p.cursor);
      auto cols = f != nullptr && !f->move ? cursor_columns(f->name) : std::nullopt;
      return cols ? std::optional{cols->size()} : std::nullopt;
    }
    if (p.record && returns_rows(*p.record)) return p.record->columns.size();
    return std::nullopt;
  }

  void describe_result(const Prepared& p) {
    if (p.kind == Classified::Kind::Stats) {
      row_description(stats_columns());
      return;
    }
    if (p.kind == Classified::Kind::Show) {
      row_description(show_columns(*p.variable));
      return;
    }
    if (p.kind == Classified::Kind::Cursor) {
      // A FETCH describes its cursor's columns once the cursor exists; a MOVE, DECLARE and CLOSE return no rows.
      const auto* f = std::get_if<ast::FetchCursor>(&*p.cursor);
      auto cols = f != nullptr && !f->move ? cursor_columns(f->name) : std::nullopt;
      if (cols) {
        row_description(*cols);
      } else {
        no_data();
      }
      return;
    }
    if (p.record && returns_rows(*p.record)) {
      row_description(p.record->columns);
    } else {
      no_data();
    }
  }

  void describe(Body& body) {
    auto what = body.byte();
    auto name = std::string{body.cstr()};
    if (what == 'S') {
      const auto& p = find_statement(name);
      (void)refit_given(p, Use::Describe);
      auto infos = p.record ? p.record->params : std::vector<ParamInfo>{};
      out_.begin('t');
      out_.i16(static_cast<std::int16_t>(infos.size()));
      for (const auto& i : infos) out_.i32(inferred_oid(i));
      out_.end();
      describe_result(p);
    } else if (what == 'P') {
      const auto& portal = find_portal(name);
      (void)refit_given(portal.prepared, Use::Describe);
      const FormatScope formats{*this, portal.result_formats};
      describe_result(portal.prepared);
    } else {
      throw SessionError("invalid DESCRIBE message subtype", "08P01");
    }
  }

  enum class Lookahead { Wait, Sync, Other, Ended };

  // Inspects the queued items after this Execute (docs/session_design.md,
  // *Running a session*). A Flush is consumed; if nothing is queued behind it
  // yet, the client may be waiting for this Execute's reply before sending
  // Sync, so the statement runs in the implicit transaction and flushes.
  auto lookahead(bool& flush_after) -> Lookahead {
    if (queue_.empty()) return Lookahead::Wait;
    while (!queue_.empty()) {
      const auto& next = queue_.front();
      if (next.kind == Input::Kind::BadMessageLength || next.kind == Input::Kind::BadStartupLength) {
        queue_.pop_front();
        fatal("08P01", "invalid message length");
        return Lookahead::Ended;
      }
      if (next.kind == Input::Kind::EndOfStream) {
        queue_.pop_front();
        close();
        return Lookahead::Ended;
      }
      if (next.kind != Input::Kind::Message) {
        queue_.pop_front();
        fatal("08P01", "invalid frontend message type 0");
        return Lookahead::Ended;
      }
      if (next.type != 'H') {
        return next.type == 'S' ? Lookahead::Sync : Lookahead::Other;
      }
      queue_.pop_front();
      flush_after = true;
      if (queue_.empty()) return Lookahead::Other;
    }
    return Lookahead::Other;
  }

  // Runs Execute; returns false only when no message after it has arrived yet
  // and lookahead is needed before choosing autocommit vs implicit transaction.
  auto execute(Body& body) -> bool {
    auto name = std::string{body.cstr()};
    if (body.i32() > 0) throw SessionError("Execute with a row limit is not supported", "0A000");
    const auto& portal = find_portal(name);
    const auto& p = portal.prepared;
    const FormatScope formats{*this, portal.result_formats};
    if (p.kind == Classified::Kind::Empty) {
      simple_reply('I');
      return true;
    }
    if (p.kind == Classified::Kind::Control) {
      // Copied: run_control may drop the portal.
      auto [control, encoding, modes, savepoint, variable] = std::tuple{p.control, p.encoding, p.modes, p.name, p.variable};
      auto flush_after = false;
      if (!in_some_block() && opens_implicit_block(control)) {
        // A SET of a transaction mode or default, first of two or more
        // statements, runs in the implicit block as PostgreSQL's does: the
        // block's modes are the defaults it found, and a failure undoes it.
        switch (lookahead(flush_after)) {
          case Lookahead::Wait: return false;
          case Lookahead::Ended: return true;
          case Lookahead::Sync: break;
          case Lookahead::Other: start_implicit(); break;
        }
      }
      complete(run_control(control, encoding, modes, savepoint, variable));
      if (flush_after) flush();
      return true;
    }
    if (p.kind == Classified::Kind::Show) {
      reply_show(*p.variable, false);
      return true;
    }
    if (p.kind == Classified::Kind::Stats) {
      reply_stats(false);
      return true;
    }
    if (p.kind == Classified::Kind::Cursor) {
      last_text_ = p.sql;
      auto reply = run_cursor(*p.cursor, portal.params);
      if (reply.returns_rows) data_rows(reply.rows);
      notices(reply.rows);
      complete(reply.tag);
      return true;
    }
    last_text_ = p.sql;
    refuse_if_failed();
    Rows rows;
    const auto& record = *p.record;
    const auto check = ResultCheck::given(record);
    enter_statement(record.command);
    if (!record.current_of.empty()) {
      rows = run_positioned(p.sql, record, check, portal.params, run_options());
    } else if (in_block_) {
      rows = txn_->execute(p.sql, check, portal.params, run_options());
    } else if (implicit_) {
      rows = implicit_->execute(p.sql, check, portal.params, run_options());
    } else {
      auto flush_after = false;
      switch (lookahead(flush_after)) {
        case Lookahead::Wait:
          return false;
        case Lookahead::Ended:
          return true;
        case Lookahead::Sync:
          // The block's one statement, as PQexecParams sends it: autocommit,
          // with its conflict retry, as a simple Query runs it.
          rows = autocommit_execute(p.sql, check, portal.params, run_options());
          break;
        case Lookahead::Other:
          start_implicit();
          block_used_ = true;
          rows = implicit_->execute(p.sql, check, portal.params, run_options());
          reply(record, rows);
          if (flush_after) flush();
          return true;
      }
    }
    reply(record, rows);
    return true;
  }

  // Two or more statements before Sync: PostgreSQL's implicit transaction,
  // started by the first and committed at Sync.
  void start_implicit() {
    start_modes();
    defaults_at_begin_ = defaults_;
    implicit_.emplace(db_.begin(txn_options()));
    txn_started_ = std::chrono::steady_clock::now();
  }

  // The controls that read or change what a block runs with: as the first
  // of an extended-query block, they start it. BEGIN starts its own; COMMIT,
  // ROLLBACK and the savepoints act on an explicit block; client_encoding is
  // not transactional here.
  static auto opens_implicit_block(Control c) -> bool {
    switch (c) {
      case Control::SetTransaction:
      case Control::SetCharacteristics:
      case Control::SetVariable: return true;
      case Control::Begin:
      case Control::Commit:
      case Control::Rollback:
      case Control::Savepoint:
      case Control::Release:
      case Control::RollbackTo:
      case Control::SetEncoding: return false;
    }
    return false;
  }

  void reply(const StatementRecord& record, const Rows& rows) {
    data_rows(rows);
    notices(rows);
    complete(command_tag(record.command, rows));
  }

  // A new block starts with the session's defaults (PostgreSQL's: READ
  // COMMITTED, read write, not deferrable, unless SET), no query yet.
  void start_modes() {
    read_only_ = defaults_.read_only.value();
    isolation_ = defaults_.isolation.value();
    deferrable_ = defaults_.deferrable.value();
    block_used_ = false;
  }

  // A statement about to run in a block: a read-only one takes only a SELECT
  // (25006), as PostgreSQL does; SELECT … FOR UPDATE is not told apart from it.
  // CALL name(args): its arguments bound to the procedure's types, run in
  // the block's transaction or in one of its own, and answered with the
  // INOUT and OUT values as one row, then the tag CALL.
  void run_call(const Classified& c) {
    last_text_ = c.sql;
    if (in_block_ && failed_) (void)ast::parse_call(c.sql);  // a syntax error reports that, not 25P02
    refuse_if_failed();
    // A block READ ONLY only in the session refuses every CALL; one whose
    // transaction is read-only refuses the body's first write, as PostgreSQL does.
    if (auto* b = block(); b != nullptr && read_only_ && !b->read_only()) {
      throw SessionError("cannot execute CALL in a read-only transaction", "25006");
    }
    if (in_block_ || implicit_) block_used_ = true;
    // The procedure as the block's catalog has it, in a block; its schema
    // as written, public for none (docs/catalog_design.md, *The path*).
    const auto& name = c.call->procedure;
    std::shared_ptr<const Procedure> def;
    if (auto* b = block()) {
      def = b->procedure(name.schema, name.name);
    } else {
      auto cat = db_.catalog();
      auto schema = bound::schema_id(name.schema, *cat);
      if (!schema) throw ast::SqlError{"schema \"" + name.schema + "\" does not exist", c.call->pos, kInvalidSchemaName};
      if (const auto* d = cat->procedure(QualifiedName{*schema, name.name})) def = {cat, d};
    }
    if (def == nullptr) {
      throw ast::SqlError{"procedure " + name.written() + "() does not exist", c.call->pos, kUndefinedFunction}.with_notes(
          "", "No procedure matches the given name and argument types. You might need to add explicit type casts.");
    }
    tsearch::Scope folding{tsearch::Scope::limits(), defaults_.text_search_config.value()};
    auto args = bound::call_arguments(*c.call, *def);
    const auto folded = folding.take_notices();
    auto opts = run_options();
    auto at = QualifiedName{def->schema, def->name};
    Rows rows;
    if (in_block_) {
      rows = txn_->call(at, args, opts);
    } else if (implicit_) {
      rows = implicit_->call(at, args, opts);
    } else if (defaults_.read_only.value()) {
      auto t = db_.begin(autocommit_options());  // read-only: it never conflicts
      rows = t.call(at, args, opts);
      (void)t.commit();
    } else {
      rows = db_.call(at, args, opts);
    }
    if (!rows.columns.empty()) {
      row_description(result_columns(rows));
      data_rows(rows);
    }
    for (const auto& n : folded) {
      if (std::ranges::none_of(rows.notices, [&](const Notice& r) { return r.message == n.message; })) {
        send_fields('N', "NOTICE", n.sqlstate, n.message, 0, n.detail);
      }
    }
    notices(rows);
    complete("CALL");
  }

  void enter_statement(Command command) {
    if (!in_block_ && !implicit_) return;
    if (read_only_ && command != Command::Select) {
      throw SessionError("cannot execute " + std::string{command_name(command)} + " in a read-only transaction",
                         "25006");
    }
    block_used_ = true;
  }

  void close_msg(Body& body) {
    auto what = body.byte();
    auto name = std::string{body.cstr()};
    if (what == 'S') {
      statements_.erase(name);
    } else if (what == 'P') {
      portals_.erase(name);
    } else {
      throw SessionError("invalid CLOSE message subtype", "08P01");
    }
    simple_reply('3');
  }

  Database& db_;
  const SessionConfig& cfg_;
  std::function<void(std::string_view)> on_flush_;
  std::deque<Input> queue_;
  Out out_;
  std::string application_name_;
  int extra_float_digits_{1};  // as startup asked: 1 to 3 all write the shortest exact text
  // The startup packet's user: what CURRENT_USER and SESSION_USER return.
  // Every session is the bootstrap superuser, whatever it names.
  std::string user_;
  std::string encoding_{"UTF8"};  // client_encoding, as ParameterStatus reports it
  std::string last_text_;         // the statement an error's position is into
  std::vector<std::int16_t> result_formats_;  // the answered portal's (FormatScope); empty: text
  std::map<std::string, Prepared> statements_;
  std::map<std::string, Portal> portals_;
  std::map<std::string, SessionCursor> cursors_;  // the block's cursors; they share the portals' namespace
  // The explicit block's savepoints, oldest first, each with the read-only
  // mode it was taken in: PostgreSQL's subtransaction restores it when it ends.
  // The parameters' values when it was taken, which ROLLBACK TO restores.
  struct SessionSavepoint {
    std::string name;
    bool read_only{false};
    TransactionDefaults defaults;
  };
  std::vector<SessionSavepoint> savepoints_;
  bool read_only_{false};   // SET TRANSACTION READ ONLY, for the block that is open
  IsolationLevel isolation_{IsolationLevel::ReadCommitted};  // the open block's named level
  bool deferrable_{false};  // the open block's DEFERRABLE
  TransactionDefaults defaults_;           // the session's
  TransactionDefaults defaults_at_begin_;  // as the open block found them: its ROLLBACK restores them
  bool block_used_{false};  // the open block has run a statement
  std::optional<Transaction> txn_;       // the explicit block's, from BEGIN
  std::optional<Transaction> implicit_;  // an extended block of several statements, outside BEGIN
  bool in_block_{false};                 // inside BEGIN
  bool failed_{false};                   // the explicit block failed: E until COMMIT or ROLLBACK
  bool skip_to_sync_{false};
  bool started_{false};
  bool waiting_for_lookahead_{false};
  bool ended_{false};  // the stream ended, or a FATAL was sent: nothing more is read
  bool fatal_sent_{false};
  bool after_ready_{false};   // ReadyForQuery sent, and no message taken since: the session is idle
  bool cancel_only_{false};   // admit_cancel_only()
  CancelFlag cancel_;                                     // set by a CancelRequest naming key_pid_
  std::int32_t key_pid_{0};                               // in cfg_.cancels while nonzero
  std::chrono::steady_clock::time_point opened_;           // the startup timeout counts from here
  std::chrono::steady_clock::time_point txn_started_{};  // of the open block, explicit or implicit
  std::chrono::steady_clock::time_point txn_deadline_{}; // the running statement's transaction's; epoch: none
};

// Fixed worker pool scheduling sessions one turn at a time
// (docs/session_design.md, *Running a session*). Each Slot has its own mutex
// for inbox/outbox handoff with the I/O loop, and each worker has its own
// queue so workers do not contend on a single global mutex. When a connection
// has no unsent backlog on the loop, the worker sends reply bytes directly
// with non-blocking MSG_DONTWAIT and only hands over to the loop on EAGAIN.
export class Pool {
public:
  static constexpr std::size_t kNoPreference = static_cast<std::size_t>(-1);

  struct Slot {
    enum class State { Idle, Queued, Running };

    Slot(Database& db, const SessionConfig& cfg, Pool& pool, int sock_fd, void* user_tag, std::size_t pref,
         std::function<void(void*)> wake_cb)
        : session{db, cfg, [this, &pool](std::string_view bytes) { pool.write_or_queue(*this, bytes); }},
          fd{sock_fd},
          tag{user_tag},
          preferred_worker{pref},
          on_wake{std::move(wake_cb)} {}

    Session session;  // owned by the running worker (State::Running), or idle
    Framer framer{};  // owned by the running worker (State::Running), or idle
    std::mutex mu;
    State state{State::Idle};
    std::string raw_in;
    std::deque<Input> inbox;
    std::string outbox;
    int fd{-1};
    void* tag{nullptr};
    std::size_t preferred_worker{kNoPreference};
    std::function<void(void*)> on_wake;
    bool loop_writing{false};
    // The reply bytes the loop holds, queued and in flight, as of its last
    // drain(); with outbox, what the client has not taken.
    std::size_t loop_unsent{0};
    // Runnable, but held back until the client takes enough of its reply
    // (SessionConfig::max_unsent_bytes); a drain() under the bound queues it.
    bool output_blocked{false};
    bool in_woken{false};
    bool stopping{false};
    bool dropped{false};
    bool session_ended{false};
    std::size_t turns{0};
    std::size_t worker_migrations{0};
    std::thread::id last_worker{};
    std::size_t running_on{kNoPreference};  // the worker running it (State::Running)
    Timeout expired{Timeout::None};          // set by expire(): the next turn ends the session on it
    // Set by the worker at the end of each turn, read by the loop through
    // drain(): when the session, if it stays idle, is to be ended, and why.
    std::chrono::steady_clock::time_point idle_at{};
    Timeout idle_kind{Timeout::None};
  };

  struct Status {
    bool ended{false};
    bool idle{false};
    std::size_t turns{0};
    std::size_t worker_migrations{0};
    std::chrono::steady_clock::time_point idle_at{};
    Timeout idle_kind{Timeout::None};
  };

  Pool(Database& db, const SessionConfig& cfg, std::size_t workers, std::function<void()> on_wake = {},
       std::span<const int> cpus = {})
      : db_{db}, cfg_{cfg}, on_wake_{std::move(on_wake)} {
    auto n = workers == 0 ? 1 : workers;
    wq_.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      wq_.push_back(std::make_unique<WorkerQueue>());
      wq_.back()->wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
      if (wq_.back()->wake_fd < 0) throw std::system_error{errno, std::generic_category(), "eventfd"};
    }
    workers_.reserve(n);
    try {
      for (std::size_t i = 0; i < n; ++i) {
        int cpu = cpus.empty() ? -1 : cpus[i % cpus.size()];
        workers_.emplace_back([this, i, cpu] {
          if (cpu >= 0) {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(static_cast<std::size_t>(cpu), &set);
            (void)pthread_setaffinity_np(pthread_self(), sizeof set, &set);
          }
          worker_loop(i);
        });
      }
    } catch (...) {
      shutdown();  // the workers already started: ~Pool does not run for a constructor that throws
      throw;
    }
  }

  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;
  ~Pool() { shutdown(); }

  // `cancel_only`: Session::admit_cancel_only, for a connection past
  // --max-connections.
  [[nodiscard]] auto open(int fd = -1, void* tag = nullptr, std::size_t preferred_worker = kNoPreference,
                          std::function<void(void*)> wake_cb = {}, bool cancel_only = false)
      -> std::shared_ptr<Slot> {
    auto slot = std::make_shared<Slot>(db_, cfg_, *this, fd, tag, preferred_worker, std::move(wake_cb));
    if (cancel_only) slot->session.admit_cancel_only();  // no worker has seen the slot yet
    // The startup timeout runs from here: the loop arms it from drain()
    // before the session has run a turn.
    std::tie(slot->idle_at, slot->idle_kind) = slot->session.idle_deadline(std::chrono::steady_clock::now());
    return slot;
  }

  void detach(const std::shared_ptr<Slot>& slot) {
    auto running_on = kNoPreference;
    {
      std::lock_guard<std::mutex> lock{slot->mu};
      slot->fd = -1;
      slot->tag = nullptr;
      slot->in_woken = false;
      if (slot->state == Slot::State::Running) running_on = slot->running_on;
    }
    wake_parked(running_on);
  }
  void submit(const std::shared_ptr<Slot>& slot, std::span<Input> inputs) {
    if (inputs.empty()) return;
    auto need_schedule = false;
    {
      std::lock_guard<std::mutex> lock{slot->mu};
      if (slot->dropped || slot->session_ended) return;
      for (auto& in : inputs) slot->inbox.push_back(std::move(in));
      need_schedule = schedule_locked(*slot);
    }
    if (need_schedule) enqueue_slot(slot);
  }

  void submit(const std::shared_ptr<Slot>& slot, Input in) {
    submit(slot, std::span<Input>{&in, 1});
  }

  void submit_bytes(const std::shared_ptr<Slot>& slot, std::string_view bytes) {
    if (bytes.empty()) return;
    auto need_schedule = false;
    {
      std::lock_guard<std::mutex> lock{slot->mu};
      if (slot->dropped || slot->session_ended) return;
      slot->raw_in.append(bytes);
      need_schedule = schedule_locked(*slot);
    }
    if (need_schedule) enqueue_slot(slot);
  }

  void stop(const std::shared_ptr<Slot>& slot) {
    auto need_schedule = false;
    auto running_on = kNoPreference;
    {
      std::lock_guard<std::mutex> lock{slot->mu};
      if (slot->dropped || slot->session_ended) return;
      slot->stopping = true;
      if (slot->state == Slot::State::Idle) {
        slot->state = Slot::State::Queued;
        need_schedule = true;
      } else if (slot->state == Slot::State::Running) {
        running_on = slot->running_on;
      }
    }
    if (need_schedule) enqueue_slot(slot);
    wake_parked(running_on);
  }

  // The loop's timer for `kind` fired: ends the session on it, on a worker,
  // if it is still idle on that same timeout and its deadline has passed.
  // False, doing nothing, if the session ran or received bytes meanwhile, or
  // the timer fired before the deadline: one armed for an earlier idle
  // period, or early on the loop's cached clock. The loop then re-arms from
  // drain().
  auto expire(const std::shared_ptr<Slot>& slot, Timeout kind) -> bool {
    {
      std::lock_guard<std::mutex> lock{slot->mu};
      if (kind == Timeout::None || slot->dropped || slot->session_ended || slot->stopping) return false;
      if (!slot->raw_in.empty() || !slot->inbox.empty()) return false;
      if (slot->idle_kind != kind || std::chrono::steady_clock::now() < slot->idle_at) return false;
      if (!schedule_locked(*slot)) return false;
      slot->expired = kind;
    }
    enqueue_slot(slot);
    return true;
  }

  void drop(const std::shared_ptr<Slot>& slot) {
    auto need_schedule = false;
    auto running_on = kNoPreference;
    {
      std::lock_guard<std::mutex> lock{slot->mu};
      slot->dropped = true;
      slot->outbox.clear();
      if (!slot->session_ended && slot->state == Slot::State::Idle) {
        slot->state = Slot::State::Queued;
        need_schedule = true;
      } else if (slot->state == Slot::State::Running) {
        running_on = slot->running_on;
      }
    }
    if (need_schedule) enqueue_slot(slot);
    wake_parked(running_on);
  }

  // The loop takes the reply bytes queued for it into `out`, and reports the
  // session's state. `in_flight` is the bytes of its write in progress: with
  // `out`, what it holds unsent. A session held back on its output is queued
  // once that is under the bound.
  [[nodiscard]] auto drain(const std::shared_ptr<Slot>& slot, std::string& out, std::size_t in_flight = 0) -> Status {
    Status st;
    auto resume = false;
    {
      std::lock_guard<std::mutex> lock{slot->mu};
      slot->in_woken = false;
      if (!slot->outbox.empty()) {
        if (out.empty()) {
          out = std::move(slot->outbox);
        } else {
          out.append(slot->outbox);
        }
        slot->outbox.clear();
        slot->loop_writing = true;
      } else if (out.empty() && in_flight == 0) {
        slot->loop_writing = false;
      }
      slot->loop_unsent = out.size() + in_flight;
      if (slot->output_blocked && slot->loop_unsent <= cfg_.max_unsent_bytes) {
        slot->output_blocked = false;
        resume = !slot->dropped && !slot->session_ended && schedule_locked(*slot);
      }
      st = {slot->session_ended, slot->state == Slot::State::Idle && !slot->output_blocked, slot->turns,
            slot->worker_migrations, slot->idle_at, slot->idle_kind};
    }
    if (resume) enqueue_slot(slot);
    return st;
  }

  void shutdown() noexcept {
    if (shutdown_.exchange(true)) return;
    for (auto& w : wq_) {
      {
        std::lock_guard<std::mutex> lock{w->mu};
        w->shutdown = true;
      }
      w->cv.notify_all();
      poke(*w);
    }
    for (auto& t : workers_) {
      if (t.joinable()) t.join();
    }
    for (auto& w : wq_) {
      if (w->wake_fd >= 0) ::close(w->wake_fd);
      w->wake_fd = -1;
    }
  }

private:
  // How long a worker waits on its session's socket for the client's next
  // statement before handing the session back to the loop.
  static constexpr int kBurstWaitMs = 10;

  struct alignas(64) WorkerQueue {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::shared_ptr<Slot>> queue;
    std::atomic<std::size_t> len{0};    // queue.size(), read without the lock
    std::atomic<bool> busy{false};
    std::atomic<bool> parked{false};    // waiting on its session's socket and wake_fd
    int wake_fd{-1};                    // eventfd: ends a parked wait
    bool shutdown{false};
  };

  static void poke(WorkerQueue& w) noexcept {
    std::uint64_t one = 1;
    (void)!::write(w.wake_fd, &one, sizeof one);
  }

  // The one rule for queueing a session the loop hands work: idle, and not
  // held back on its output. Caller holds slot.mu; true when it must call
  // enqueue_slot. stop() and drop() queue a held-back session too: ending
  // it sends nothing more.
  static auto schedule_locked(Slot& slot) noexcept -> bool {
    if (slot.state != Slot::State::Idle || slot.output_blocked) return false;
    slot.state = Slot::State::Queued;
    return true;
  }

  // Moves what the loop handed over into the session: its bytes, framed
  // with slot.mu released, then its Inputs, in the order the loop read
  // them. Caller holds slot.mu through `lock`.
  void take_input(Slot& slot, std::unique_lock<std::mutex>& lock, std::string& raw, std::vector<Input>& scratch) {
    if (!slot.raw_in.empty()) {
      raw.swap(slot.raw_in);
      slot.raw_in.clear();
      lock.unlock();
      feed_raw(slot, raw, scratch);
      raw.clear();
      lock.lock();
    }
    while (!slot.inbox.empty()) {
      slot.session.push(std::move(slot.inbox.front()));
      slot.inbox.pop_front();
    }
  }

  void wake_parked(std::size_t idx) noexcept {
    if (idx < wq_.size() && wq_[idx]->parked.load()) poke(*wq_[idx]);
  }

  void enqueue_slot(const std::shared_ptr<Slot>& slot) {
    queued_slots_.fetch_add(1);
    auto n = wq_.size();
    auto start = slot->preferred_worker < n
                     ? slot->preferred_worker
                     : next_worker_.fetch_add(1, std::memory_order_relaxed) % n;
    // An idle worker first; else one parked on its session's socket, which
    // yields at once when poked; else the start, which may be in a commit.
    auto chosen = n;
    auto parked = n;
    for (std::size_t i = 0; i < n; ++i) {
      auto idx = (start + i) % n;
      if (!wq_[idx]->busy.load(std::memory_order_relaxed)) {
        chosen = idx;
        break;
      }
      if (parked == n && wq_[idx]->parked.load(std::memory_order_relaxed)) parked = idx;
    }
    if (chosen == n) chosen = parked < n ? parked : start;
    auto& w = *wq_[chosen];
    {
      std::lock_guard<std::mutex> lock{w.mu};
      w.queue.push_back(slot);
      w.len.fetch_add(1, std::memory_order_relaxed);
      w.busy.store(true, std::memory_order_relaxed);
    }
    w.cv.notify_one();
    // Its worker may be parked on another session's socket: end the wait so
    // the session queued behind it runs.
    if (w.parked.load()) poke(w);
  }

  auto pop_slot(std::size_t my_idx) -> std::shared_ptr<Slot> {
    auto n = wq_.size();
    auto& mine = *wq_[my_idx];
    for (;;) {
      {
        std::lock_guard<std::mutex> lock{mine.mu};
        if (!mine.queue.empty()) {
          auto s = std::move(mine.queue.front());
          mine.queue.pop_front();
          mine.len.fetch_sub(1, std::memory_order_relaxed);
          mine.busy.store(true, std::memory_order_relaxed);
          queued_slots_.fetch_sub(1, std::memory_order_relaxed);
          return s;
        }
      }
      for (std::size_t i = 1; i < n; ++i) {
        auto& other = *wq_[(my_idx + i) % n];
        if (other.len.load(std::memory_order_relaxed) == 0) continue;
        std::lock_guard<std::mutex> lock{other.mu};
        if (!other.queue.empty()) {
          auto s = std::move(other.queue.front());
          other.queue.pop_front();
          other.len.fetch_sub(1, std::memory_order_relaxed);
          mine.busy.store(true, std::memory_order_relaxed);
          queued_slots_.fetch_sub(1, std::memory_order_relaxed);
          return s;
        }
      }
      std::unique_lock<std::mutex> lock{mine.mu};
      while (!mine.shutdown && mine.queue.empty()) {
        mine.busy.store(false, std::memory_order_relaxed);
        mine.cv.wait(lock);
      }
      if (mine.shutdown && mine.queue.empty()) return nullptr;
    }
  }

  void notify_loop(Slot& slot) {
    std::function<void(void*)> cb;
    void* t = nullptr;
    {
      std::lock_guard<std::mutex> lock{slot.mu};
      if (!slot.in_woken) {
        slot.in_woken = true;
        cb = slot.on_wake;
        t = slot.tag;
      }
    }
    if (cb && t != nullptr) {
      cb(t);
    } else if (on_wake_) {
      on_wake_();
    }
  }

  void write_or_queue(Slot& slot, std::string_view bytes) {
    if (bytes.empty()) return;
    int fd = -1;
    {
      std::lock_guard<std::mutex> lock{slot.mu};
      if (slot.dropped) return;
      if (slot.fd < 0 || slot.loop_writing || !slot.outbox.empty()) {
        slot.outbox.append(bytes);
        slot.loop_writing = true;
      } else {
        fd = slot.fd;
      }
    }
    if (fd < 0) {
      notify_loop(slot);
      return;
    }

    std::size_t done = 0;
    auto send_failed = false;
    while (done < bytes.size()) {
      auto n = ::send(fd, bytes.data() + done, bytes.size() - done, MSG_NOSIGNAL | MSG_DONTWAIT);
      if (n > 0) {
        done += static_cast<std::size_t>(n);
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
      send_failed = true;
      break;
    }
    if (done == bytes.size() && !send_failed) return;

    {
      std::lock_guard<std::mutex> lock{slot.mu};
      if (send_failed) {
        slot.dropped = true;
        slot.outbox.clear();
      } else if (!slot.dropped) {
        slot.outbox.append(bytes.substr(done));
        slot.loop_writing = true;
      }
    }
    notify_loop(slot);
  }

  void feed_raw(Slot& slot, std::string_view raw, std::vector<Input>& scratch) {
    if (raw.empty()) return;
    scratch.clear();
    slot.framer.push(raw, scratch);
    for (auto& in : scratch) slot.session.push(std::move(in));
    scratch.clear();
  }

  void flush_session_output(Slot& slot) {
    auto rem = slot.session.output();
    if (!rem.empty()) {
      write_or_queue(slot, rem);
      slot.session.clear_output();
    }
  }

  void worker_loop(std::size_t my_idx) {
    auto tid = std::this_thread::get_id();
    std::string local_raw;
    std::vector<Input> scratch;
    char recv_buf[16 << 10];

    for (;;) {
      auto slot = pop_slot(my_idx);
      if (!slot) return;
      auto dropped = false;
      auto stopping = false;
      auto expired = Timeout::None;
      {
        std::unique_lock<std::mutex> lock{slot->mu};
        slot->state = Slot::State::Running;
        slot->running_on = my_idx;
        if (slot->turns > 0 && slot->last_worker != tid) ++slot->worker_migrations;
        slot->last_worker = tid;
        ++slot->turns;
        take_input(*slot, lock, local_raw, scratch);
        dropped = slot->dropped;
        stopping = slot->stopping;
        expired = std::exchange(slot->expired, Timeout::None);
      }

      if (dropped) {
        slot->session.close();
      } else if (stopping) {
        slot->session.stop();
        flush_session_output(*slot);
      } else if (expired != Timeout::None) {
        slot->session.expire(expired);
        flush_session_output(*slot);
      } else {
        for (;;) {
          slot->session.step();
          flush_session_output(*slot);
          if (slot->session.ended() || wq_.size() == 1 || queued_slots_.load(std::memory_order_relaxed) > 0 ||
              shutdown_.load(std::memory_order_relaxed)) {
            break;
          }
          int fd = -1;
          {
            std::lock_guard<std::mutex> lock{slot->mu};
            if (slot->dropped || slot->stopping || slot->loop_writing) break;
            fd = slot->fd;
          }
          if (slot->session.runnable()) {
            std::lock_guard<std::mutex> lock{slot->mu};
            ++slot->turns;
            continue;
          }
          if (fd < 0) break;

          // Active-session fast path: while no other session is queued, wait
          // here for the client's next statement and run it without bouncing
          // through the libuv loop. The wait ends on the socket, on wake_fd
          // (a session queued behind this worker, stop, drop, detach or
          // shutdown), or after kBurstWaitMs.
          auto& me = *wq_[my_idx];
          auto got_bytes = false;
          auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{kBurstWaitMs};
          for (;;) {
            auto n = ::recv(fd, recv_buf, sizeof recv_buf, MSG_DONTWAIT);
            if (n > 0) {
              feed_raw(*slot, std::string_view{recv_buf, static_cast<std::size_t>(n)}, scratch);
              got_bytes = true;
              if (slot->session.runnable()) break;
              continue;
            }
            if (n == 0) {
              slot->session.push({Input::Kind::EndOfStream, '\0', {}});
              slot->session.step();
              got_bytes = false;
              break;
            }
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
              std::lock_guard<std::mutex> lock{slot->mu};
              slot->dropped = true;
              got_bytes = false;
              break;
            }
            auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0) break;
            // parked before the checks, so an enqueue, stop, drop or detach
            // after them sees it and pokes wake_fd.
            me.parked.store(true);
            if (queued_slots_.load() > 0 || shutdown_.load()) {
              me.parked.store(false);
              break;
            }
            {
              std::lock_guard<std::mutex> lock{slot->mu};
              if (slot->stopping || slot->dropped || slot->fd < 0) {
                me.parked.store(false);
                break;
              }
            }
            pollfd pfds[2]{{fd, POLLIN, 0}, {me.wake_fd, POLLIN, 0}};
            auto ready = ::poll(pfds, 2, static_cast<int>(left.count()));
            me.parked.store(false);
            if (ready > 0 && (pfds[1].revents & POLLIN) != 0) {
              std::uint64_t count = 0;
              (void)!::read(me.wake_fd, &count, sizeof count);
              break;
            }
          }
          if (!got_bytes || !slot->session.runnable()) break;
          {
            std::lock_guard<std::mutex> lock{slot->mu};
            if (slot->dropped || slot->stopping) break;
            ++slot->turns;
          }
        }
      }

      auto requeue = false;
      auto need_loop_wake = false;
      {
        std::unique_lock<std::mutex> lock{slot->mu};
        take_input(*slot, lock, local_raw, scratch);
        if (slot->dropped && !slot->session.ended()) {
          lock.unlock();
          slot->session.close();
          lock.lock();
          slot->outbox.clear();
        } else if (slot->stopping && !slot->session.ended()) {
          lock.unlock();
          slot->session.stop();
          flush_session_output(*slot);
          lock.lock();
        }
        slot->session_ended = slot->session.ended();
        std::tie(slot->idle_at, slot->idle_kind) = slot->session.idle_deadline(std::chrono::steady_clock::now());
        const auto runnable = !slot->dropped && !slot->session_ended && slot->session.runnable();
        // A client that takes no reply holds the next statement back, and
        // the loop, seeing the session not idle, reads nothing more from it.
        slot->output_blocked = runnable && cfg_.max_unsent_bytes != 0 &&
                               slot->outbox.size() + slot->loop_unsent > cfg_.max_unsent_bytes;
        requeue = runnable && !slot->output_blocked;
        slot->state = requeue ? Slot::State::Queued : Slot::State::Idle;
        need_loop_wake = !requeue || !slot->outbox.empty() || slot->session_ended || slot->dropped || slot->stopping;
      }
      if (requeue) enqueue_slot(slot);
      if (need_loop_wake) notify_loop(*slot);
    }
  }

  Database& db_;
  const SessionConfig& cfg_;
  std::function<void()> on_wake_;
  std::vector<std::unique_ptr<WorkerQueue>> wq_;
  std::vector<std::thread> workers_;
  std::atomic<std::size_t> next_worker_{0};
  std::atomic<std::size_t> queued_slots_{0};
  std::atomic<bool> shutdown_{false};
};
auto too_many_connections() -> std::string {
  Out out;
  out.begin('E');
  for (auto [code, value] : {std::pair{'S', "FATAL"}, std::pair{'V', "FATAL"}, std::pair{'C', "53300"},
                             std::pair{'M', "sorry, too many clients already"}}) {
    out.raw(code);
    out.cstr(value);
  }
  out.raw('\0');
  out.end();
  return std::string{out.data()};
}

}  // namespace bytecask::sql::pg

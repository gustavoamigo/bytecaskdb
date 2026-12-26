// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// tsearch.cppm — PostgreSQL 17's text search over UTF-8 text
// (docs/text_search_design.md): tsvector and tsquery values, to_tsvector,
// the tsquery functions, @@, and the functions and operators over the two
// types. The one importer of tsearch/pg_tsearch.h,
// PostgreSQL's own code: its results are copied out before its memory goes,
// and its errors come back as values.
//
// A tsvector or a tsquery is, outside a plan, a text of it (SqlKind::TsVector,
// SqlKind::TsQuery): Form::Exact on its way into a plan, its output function's
// in a result. Inside a plan and in a row it is its value: the bytes
// PostgreSQL stores for it (Form::Value), which are equal for equal values.

module;
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bytecaskdb-sql-layer/tsearch/pg_tsearch.h"

export module bytecask.sql.tsearch;

import bytecask.sql.sqlstate;

export namespace bytecask::sql::tsearch {

// One of the text search configurations PostgreSQL installs, by its number in
// this build: a plan may hold it, and nothing stored may.
enum class Config : std::uint8_t { Simple = PG_TS_SIMPLE };

// The configuration pg_catalog.<name>, and its name.
[[nodiscard]] auto config_named(std::string_view name) noexcept -> std::optional<Config>;
[[nodiscard]] auto config_name(Config config) noexcept -> std::string_view;
// default_text_search_config where nothing sets it.
[[nodiscard]] auto default_config() -> Config;

struct Failure;

// The configuration a string names, as regconfigin reads one: `english`,
// `pg_catalog.english`, quoted or not. A number, which there is an OID, is
// refused.
[[nodiscard]] auto config_of(std::string_view text) -> std::expected<Config, Failure>;

// The forms a tsvector or a tsquery is given and taken in: its text, its
// binary form on the wire (tsvectorsend, tsquerysend), or its value. Exact is
// given alone: a text that, unlike PostgreSQL's of a tsquery, always reads
// back to the same value.
enum class Form : std::uint8_t { Text = PG_TS_TEXT, Binary = PG_TS_BINARY, Value = PG_TS_VALUE, Exact = PG_TS_EXACT };

// What a tsvector is made from: one of its forms, or a document, through
// to_tsvector, which alone reads the configuration.
enum class VectorFrom : std::uint8_t {
  Text = PG_TS_VECTOR_TEXT,
  Binary = PG_TS_VECTOR_BINARY,
  Value = PG_TS_VECTOR_VALUE,
  Document = PG_TS_TO_TSVECTOR
};

// What a tsquery is made from: one of its forms, or a search text, through
// to_tsquery, plainto_tsquery, phraseto_tsquery or websearch_to_tsquery,
// which alone read the configuration.
enum class QueryFrom : std::uint8_t {
  Text = PG_TS_QUERY_TEXT,
  Binary = PG_TS_QUERY_BINARY,
  Value = PG_TS_QUERY_VALUE,
  To = PG_TS_TO_TSQUERY,
  Plain = PG_TS_PLAINTO_TSQUERY,
  Phrase = PG_TS_PHRASETO_TSQUERY,
  Web = PG_TS_WEBSEARCH_TO_TSQUERY
};

// A NOTICE of PostgreSQL's: a query of stop words alone, a word too long to
// be indexed.
struct Notice {
  std::string sqlstate;
  std::string message;
  std::string detail;

  friend auto operator==(const Notice&, const Notice&) -> bool = default;
};

// Why a call gave no value: PostgreSQL's error, or the bound of Limits it
// reached, as the statement reports either.
struct Failure {
  enum class Why : std::uint8_t { Error, Memory, Interrupted };
  Why why{Why::Error};
  SqlState state{kInternalError};
  std::string message;
  std::string detail;
  std::string hint;
};

// What bounds a call. 0, or null, is no bound, but for max_bytes beside a
// `grow`, which is then asked from the first byte.
struct Limits {
  std::uint64_t max_bytes{0};            // the memory it may use, or may use before it asks `grow` for more
  // The new bound; less than `wanted`, the bytes it needs, refuses. Must not throw.
  std::uint64_t (*grow)(void* arg, std::uint64_t wanted) noexcept {nullptr};
  void* arg{nullptr};                    // grow's
  const std::uint8_t* cancel{nullptr};   // other than 0 once another thread cancels the statement
  std::uint64_t deadline_ns{0};          // on the steady clock
};

// A statement's text search on this thread, while it is in scope: what
// bounds the calls it makes, and the notices they raise. Each notice is
// kept once, however many rows raise it, until those kept hold kNoticeBytes:
// some quote a row's text, so that every row's is another. Scopes nest; a call with no scope
// is unbounded and its notices are dropped. `config` is
// default_text_search_config, where it is known as constants are folded: the
// statement then runs once, as it is.
class Scope {
public:
  explicit Scope(Limits limits, std::optional<Config> config = std::nullopt) noexcept;
  ~Scope();
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

  [[nodiscard]] auto take_notices() -> std::vector<Notice> {
    notice_bytes_ = 0;
    return std::exchange(notices_, {});
  }

  // The bounds of the innermost scope, or none, and its configuration.
  [[nodiscard]] static auto limits() noexcept -> Limits;
  [[nodiscard]] static auto config() noexcept -> std::optional<Config>;
  // Adds to the innermost scope, if there is one.
  static void add(Notice notice);

private:
  static constexpr std::size_t kNoticeBytes = std::size_t{64} << 10;

  Limits limits_;
  std::optional<Config> config_;
  std::vector<Notice> notices_;
  std::size_t notice_bytes_{0};
  Scope* outer_;
};

// A tsvector or a tsquery made from `data`, in the form asked for. `data` may
// be any bytes, but for a value, which is one of these functions' and is not
// checked.
[[nodiscard]] auto vector(VectorFrom from, Config config, std::string_view data, Form as, Limits limits = Scope::limits())
    -> std::expected<std::string, Failure>;
[[nodiscard]] auto query(QueryFrom from, Config config, std::string_view data, Form as, Limits limits = Scope::limits())
    -> std::expected<std::string, Failure>;

// Whether bytes that may be any, a file's, are a value one of these functions
// gives.
[[nodiscard]] auto is_vector(std::string_view data) noexcept -> bool;
[[nodiscard]] auto is_query(std::string_view data, Limits limits = Scope::limits()) -> std::expected<bool, Failure>;

// PostgreSQL's functions and operators over the two types; what each reads
// of Arguments, and gives in Result, is beside pg_ts_function in
// tsearch/pg_tsearch.h.
enum class Function : std::uint8_t {
  Strip = PG_TS_STRIP,
  Length = PG_TS_LENGTH,
  SetWeight = PG_TS_SETWEIGHT,
  SetWeightOf = PG_TS_SETWEIGHT_OF,
  Concat = PG_TS_CONCAT,
  NumNode = PG_TS_NUMNODE,
  QueryTree = PG_TS_QUERYTREE,
  And = PG_TS_AND,
  Or = PG_TS_OR,
  Not = PG_TS_NOT,
  Phrase = PG_TS_PHRASE,
  Rank = PG_TS_RANK,
  RankCd = PG_TS_RANK_CD,
  Headline = PG_TS_HEADLINE,
  OfStrings = PG_TS_STRINGS_TO_TSVECTOR
};

// ts_rank's array of weights: its elements in order, and what PostgreSQL
// checks of it beside them.
struct Weights {
  std::vector<float> values{0.1F, 0.2F, 0.4F, 1.0F};
  int dimensions{1};
  bool nulls{false};
};

struct Arguments {
  std::string_view first{};   // a tsvector's or a tsquery's value
  std::string_view second{};  // the other operand's
  std::string_view text{};
  std::optional<std::string_view> options{};
  std::span<const std::string_view> strings{};
  Weights weights{};
  Config config{Config::Simple};
  std::int32_t number{0};
  char weight{'\0'};
};

struct Result {
  std::string data;  // a value of the type the function gives, or its text
  std::int32_t number{0};
  float rank{0};
};

[[nodiscard]] auto call(Function function, const Arguments& args, Limits limits = Scope::limits())
    -> std::expected<Result, Failure>;

// The weight a string gives setweight, as PostgreSQL reads a "char": its
// first byte, 0 for an empty one, or the byte `\ooo` names in octal.
[[nodiscard]] auto weight_of(std::string_view text) noexcept -> char;

// tsvector @@ tsquery, of two values.
[[nodiscard]] auto matches(std::string_view vector, std::string_view query, Limits limits = Scope::limits())
    -> std::expected<bool, Failure>;

}  // namespace bytecask::sql::tsearch

namespace bytecask::sql::tsearch {

namespace {

// TLS: scratch — the innermost Scope on this thread's stack, which outlives
// every call that reads it.
thread_local Scope* innermost{nullptr};

enum Interrupt : int { kNone, kCancelled, kTimedOut };

// The bounds of a call in the C library's terms.
struct Bounds {
  Limits limits;
  std::uint32_t asked{0};

  static auto grow(void* self, std::size_t wanted) noexcept -> std::size_t {
    const auto& l = static_cast<Bounds*>(self)->limits;
    return l.grow(l.arg, wanted);
  }

  static auto interrupted(void* self) noexcept -> int {
    auto& b = *static_cast<Bounds*>(self);
    if (b.limits.cancel != nullptr && __atomic_load_n(b.limits.cancel, __ATOMIC_RELAXED) != 0) return kCancelled;
    // The clock costs more than the flag: read one time in 16.
    if (b.limits.deadline_ns == 0 || b.asked++ % 16 != 0) return kNone;
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    return static_cast<std::uint64_t>(ns) > b.limits.deadline_ns ? kTimedOut : kNone;
  }

  [[nodiscard]] auto as_c() noexcept -> pg_ts_limits {
    auto interrupts = limits.cancel != nullptr || limits.deadline_ns != 0;
    return {.max_bytes = limits.max_bytes == 0 && limits.grow == nullptr ? std::numeric_limits<std::size_t>::max() : limits.max_bytes,
            .grow = limits.grow != nullptr ? &grow : nullptr,
            .interrupted = interrupts ? &interrupted : nullptr,
            .arg = this};
  }
};

auto text_or_empty(const char* s) -> std::string { return s == nullptr ? std::string{} : std::string{s}; }

auto failure_of(const pg_ts_result& r, const Limits& limits) -> Failure {
  using Why = Failure::Why;
  switch (r.outcome) {
    case PG_TS_NO_MEMORY: throw std::bad_alloc{};
    case PG_TS_OVER_BOUND:
      return {.why = Why::Memory,
              .state = kProgramLimitExceeded,
              .message = "the statement would hold more than its memory budget of " + std::to_string(limits.max_bytes) + " bytes"};
    case PG_TS_INTERRUPTED:
      return {.why = Why::Interrupted,
              .state = kQueryCanceled,
              .message = r.interrupt == kCancelled ? "canceling statement due to user request"
                                                   : "canceling statement due to statement timeout"};
    case PG_TS_FAILED:
    case PG_TS_DONE: break;
  }
  return {.why = Why::Error,
          .state = known_sqlstate(static_cast<const char*>(r.sqlstate)).value_or(kInternalError),
          .message = text_or_empty(r.message),
          .detail = text_or_empty(r.detail),
          .hint = text_or_empty(r.hint)};
}

// Runs `call`, one of pg_tsearch.h's, and `take` over its result, which is
// freed on every way out.
template <typename Call, typename Take>
auto run(Limits limits, const Call& call, const Take& take) -> std::expected<decltype(take(pg_ts_result{})), Failure> {
  Bounds bounds{limits};
  struct Held {
    pg_ts_result r;
    explicit Held(pg_ts_result result) noexcept : r{result} {}
    ~Held() { pg_ts_free(&r); }
    Held(const Held&) = delete;
    Held& operator=(const Held&) = delete;
  } held{call(bounds.as_c())};
  for (const auto* n = held.r.notices; n != nullptr; n = n->next) {
    Scope::add({text_or_empty(n->sqlstate), text_or_empty(n->message), text_or_empty(n->detail)});
  }
  if (held.r.outcome != PG_TS_DONE) return std::unexpected(failure_of(held.r, limits));
  return take(held.r);
}

auto as_string(const pg_ts_result& r) -> std::string { return {r.data, r.size}; }

}  // namespace

Scope::Scope(Limits limits, std::optional<Config> config) noexcept
    : limits_{limits}, config_{config}, outer_{std::exchange(innermost, this)} {}
Scope::~Scope() { innermost = outer_; }

auto Scope::limits() noexcept -> Limits { return innermost == nullptr ? Limits{} : innermost->limits_; }
auto Scope::config() noexcept -> std::optional<Config> { return innermost == nullptr ? std::nullopt : innermost->config_; }

void Scope::add(Notice notice) {
  if (innermost == nullptr) return;
  auto& s = *innermost;
  if (s.notice_bytes_ >= kNoticeBytes || std::ranges::contains(s.notices_, notice)) return;
  s.notice_bytes_ += sizeof(Notice) + notice.message.size() + notice.detail.size();
  s.notices_.push_back(std::move(notice));
}

auto config_named(std::string_view name) noexcept -> std::optional<Config> {
  for (auto n = PG_TS_SIMPLE + 0;; ++n) {
    const auto* known = pg_ts_config_name(n);
    if (known == nullptr) return std::nullopt;
    if (name == known) return static_cast<Config>(n);
  }
}

auto config_name(Config config) noexcept -> std::string_view {
  const auto* name = pg_ts_config_name(static_cast<int>(config));
  return name == nullptr ? std::string_view{} : std::string_view{name};
}

auto default_config() -> Config { return config_named("english").value(); }

namespace {

// The parts of a qualified name written in a string, as PostgreSQL's
// SplitIdentifierString reads them: an unquoted one in lower case. nullopt
// where it is no such name.
auto name_parts(std::string_view s) -> std::optional<std::vector<std::string>> {
  constexpr std::string_view kSpaces{" \t\n\r\v\f"};
  std::size_t i = 0;
  auto spaces = [&] {
    while (i < s.size() && kSpaces.contains(s[i])) ++i;
  };
  std::vector<std::string> parts;
  for (;;) {
    spaces();
    std::string part;
    if (i < s.size() && s[i] == '"') {
      for (++i;; ++i) {
        if (i == s.size()) return std::nullopt;
        if (s[i] == '"') {
          if (i + 1 == s.size() || s[i + 1] != '"') break;
          ++i;  // a doubled one is one of the name's
        }
        part.push_back(s[i]);
      }
      ++i;
    } else {
      auto end = std::min(s.find_first_of(". \t\n\r\v\f", i), s.size());
      if (end == i) return std::nullopt;
      for (auto c : s.substr(i, end - i)) part.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
      i = end;
    }
    parts.push_back(std::move(part));
    spaces();
    if (i == s.size()) return parts;
    if (s[i++] != '.') return std::nullopt;
  }
}

}  // namespace

auto config_of(std::string_view text) -> std::expected<Config, Failure> {
  auto refused = [](std::string why, SqlState state) {
    return std::unexpected(Failure{.why = Failure::Why::Error, .state = state, .message = std::move(why)});
  };
  auto digits = [](char ch) { return ch >= '0' && ch <= '9'; };
  if (text == "-" || (!text.empty() && std::ranges::all_of(text, digits))) {
    return refused("a text search configuration given by its OID is not supported yet", kFeatureNotSupported);
  }
  auto parts = name_parts(text);
  if (!parts) return refused("invalid name syntax", kInvalidName);
  std::string name;
  for (const auto& p : *parts) name += (name.empty() ? "" : ".") + p;
  if (parts->size() > 3) return refused("improper qualified name (too many dotted names): " + name, kSyntaxError);
  if (parts->size() == 3) return refused("cross-database references are not implemented: " + name, kFeatureNotSupported);
  auto system = parts->size() == 1 || parts->front() == "pg_catalog";
  auto config = system ? config_named(parts->back()) : std::nullopt;
  if (!config) return refused("text search configuration \"" + name + "\" does not exist", kUndefinedObject);
  return *config;
}

auto call(Function function, const Arguments& args, Limits limits) -> std::expected<Result, Failure> {
  auto bytes = [](std::string_view s) { return pg_ts_bytes{s.data(), s.size()}; };
  std::vector<pg_ts_bytes> strings;
  for (auto s : args.strings) strings.push_back(bytes(s));
  const auto& w = args.weights;
  const pg_ts_arguments in{.first = bytes(args.first),
                           .second = bytes(args.second),
                           .text = bytes(args.text),
                           .options = args.options ? pg_ts_bytes{args.options->empty() ? "" : args.options->data(), args.options->size()}
                                                   : pg_ts_bytes{nullptr, 0},
                           .strings = strings.data(),
                           .string_count = strings.size(),
                           .weights = {w.values.data(), static_cast<int>(w.values.size()), w.dimensions, w.nulls},
                           .config = static_cast<int>(args.config),
                           .number = args.number,
                           .weight = args.weight};
  return run(limits, [&](pg_ts_limits l) { return pg_ts_call(l, static_cast<pg_ts_function>(function), &in); },
             [](const pg_ts_result& r) {
               return Result{.data = r.data == nullptr ? std::string{} : as_string(r), .number = r.number, .rank = r.rank};
             });
}

auto weight_of(std::string_view text) noexcept -> char {
  auto octal = [](char c) { return c >= '0' && c <= '7'; };
  if (text.size() == 4 && text[0] == '\\' && std::ranges::all_of(text.substr(1), octal)) {
    return static_cast<char>((text[1] - '0') * 64 + (text[2] - '0') * 8 + (text[3] - '0'));
  }
  return text.empty() ? '\0' : text.front();
}

auto vector(VectorFrom from, Config config, std::string_view data, Form as, Limits limits) -> std::expected<std::string, Failure> {
  return run(limits,
             [&](pg_ts_limits l) {
               return pg_ts_vector(l, static_cast<pg_ts_vector_source>(from), static_cast<int>(config), data.data(), data.size(),
                                   static_cast<pg_ts_form>(as));
             },
             as_string);
}

auto query(QueryFrom from, Config config, std::string_view data, Form as, Limits limits) -> std::expected<std::string, Failure> {
  return run(limits,
             [&](pg_ts_limits l) {
               return pg_ts_query(l, static_cast<pg_ts_query_source>(from), static_cast<int>(config), data.data(), data.size(),
                                  static_cast<pg_ts_form>(as));
             },
             as_string);
}

auto is_vector(std::string_view data) noexcept -> bool { return pg_ts_is_vector(data.data(), data.size()); }

auto is_query(std::string_view data, Limits limits) -> std::expected<bool, Failure> {
  return run(limits, [&](pg_ts_limits l) { return pg_ts_is_query(l, data.data(), data.size()); },
             [](const pg_ts_result& r) { return r.matches; });
}

auto matches(std::string_view vector, std::string_view query, Limits limits) -> std::expected<bool, Failure> {
  return run(limits,
             [&](pg_ts_limits l) { return pg_ts_match(l, vector.data(), vector.size(), query.data(), query.size()); },
             [](const pg_ts_result& r) { return r.matches; });
}

}  // namespace bytecask::sql::tsearch

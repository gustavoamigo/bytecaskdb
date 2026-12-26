// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The property the text search fuzz target holds every input to
// (docs/text_search_design.md, *Tests*), shared by fuzz_tsearch.cpp and the
// deterministic mutation run in tests/tsearch_test.cpp. Include it after
// `import bytecask.sql.tsearch;`.
//
// Any bytes, as a document, a search text, and each type's text and binary
// form, give a value or an error with a SQLSTATE, never undefined behaviour
// or a hang. A value's exact and binary forms read back as the same bytes,
// and a value matches or not, without an error. Each function over the values
// gives one that reads back so too, or a rank that is a number, and a
// headline an error only for a text it cannot parse. Any bytes are a value,
// or are said to be none. A
// query may nest too deep for a step after the one that made it (54001),
// sooner under a sanitizer, whose stack frames are larger.

#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace tsearch_fuzz {

namespace ts = bytecask::sql::tsearch;

// Enough for a value of any input of a fuzzer's size. A binary form says how
// many words follow and is given the memory for them first, up to 1 GB, as
// in PostgreSQL: such a one may end at this bound.
inline constexpr ts::Limits kLimits{.max_bytes = 64u << 20};

inline auto settled(const std::expected<std::string, ts::Failure>& r, bool binary) -> bool {
  using Why = ts::Failure::Why;
  return r.has_value() || (binary && r.error().why == Why::Memory) || (r.error().why == Why::Error && !r.error().message.empty());
}

// Equal values are equal bytes: each form a value reads back from gives the
// value's own.
inline auto vector_holds(const std::string& value) -> bool {
  using enum ts::VectorFrom;
  constexpr auto kSimple = ts::Config::Simple;
  if (!ts::is_vector(value)) return false;
  auto text = ts::vector(Value, kSimple, value, ts::Form::Text, kLimits);
  auto binary = ts::vector(Value, kSimple, value, ts::Form::Binary, kLimits);
  return text && binary && ts::vector(Text, kSimple, *text, ts::Form::Value, kLimits) == value &&
         ts::vector(Binary, kSimple, *binary, ts::Form::Value, kLimits) == value;
}

template <typename T>
auto too_deep(const std::expected<T, ts::Failure>& r) -> bool {
  return !r && r.error().message == "stack depth limit exceeded";
}

inline auto query_holds(const std::string& value) -> bool {
  using enum ts::QueryFrom;
  constexpr auto kSimple = ts::Config::Simple;
  if (!ts::is_query(value, kLimits).value_or(false)) return false;
  auto reads_back = [&](ts::QueryFrom from, ts::Form as) {
    auto form = ts::query(Value, kSimple, value, as, kLimits);
    if (!form) return too_deep(form);
    auto again = ts::query(from, kSimple, *form, ts::Form::Value, kLimits);
    return again ? *again == value : too_deep(again);
  };
  if (!reads_back(Text, ts::Form::Exact) || !reads_back(Binary, ts::Form::Binary)) return false;
  // PostgreSQL's text loses parentheses, so it reads back as a query of the
  // same text, or has too many NOTs in a row.
  auto text = ts::query(Value, kSimple, value, ts::Form::Text, kLimits);
  if (!text) return too_deep(text);
  auto again = ts::query(Text, kSimple, *text, ts::Form::Text, kLimits);
  return again ? *again == *text : too_deep(again) || again.error().message == "tsquery is too complex";
}

// What each function gives of a document's value, a query's and the text.
inline auto functions_hold(ts::Config config, std::string_view data, const std::string& vector, const std::string& query) -> bool {
  using enum ts::Function;
  using Args = ts::Arguments;
  const auto word = data.substr(0, 3);
  for (const auto& [function, args] : {std::pair{Strip, Args{.first = vector}}, std::pair{Concat, Args{.first = vector, .second = vector}},
                                       std::pair{SetWeight, Args{.first = vector, .weight = 'B'}},
                                       std::pair{SetWeightOf, Args{.first = vector, .strings = {&word, 1}, .weight = 'C'}}}) {
    auto made = ts::call(function, args, kLimits);
    // A word cut inside a character is no text.
    if (made ? !vector_holds(made->data) : function != SetWeightOf || made.error().state.view() != "22021") return false;
  }
  for (const auto& [function, args] : {std::pair{And, Args{.first = query, .second = query}}, std::pair{Or, Args{.first = query, .second = query}},
                                       std::pair{Phrase, Args{.first = query, .second = query, .number = 16384}},
                                       std::pair{Not, Args{.first = query}}}) {
    auto made = ts::call(function, args, kLimits);
    if (made ? !query_holds(made->data) : !too_deep(made)) return false;
  }
  for (auto function : {Rank, RankCd}) {
    for (auto method : {0, 63}) {
      auto made = ts::call(function, Args{.first = vector, .second = query, .number = method}, kLimits);
      if (made ? !std::isfinite(made->rank) : !too_deep(made)) return false;
    }
  }
  auto nodes = ts::call(NumNode, Args{.first = query}, kLimits);
  auto length = ts::call(Length, Args{.first = vector}, kLimits);
  if (!nodes || nodes->number < 0 || !length || length->number < 0) return false;
  auto tree = ts::call(QueryTree, Args{.first = query}, kLimits);
  if (!tree && !too_deep(tree)) return false;
  auto headline = ts::call(Headline, Args{.first = query, .text = data, .options = "MaxFragments=2", .config = config}, kLimits);
  return headline.has_value() || headline.error().why == ts::Failure::Why::Error;
}

inline auto holds(ts::Config config, std::string_view data) -> bool {
  if (ts::is_vector(data) && !vector_holds(std::string{data})) return false;
  if (ts::is_query(data, kLimits).value_or(false) && !query_holds(std::string{data})) return false;
  std::string document;
  for (auto from : {ts::VectorFrom::Document, ts::VectorFrom::Text, ts::VectorFrom::Binary}) {
    auto v = ts::vector(from, config, data, ts::Form::Value, kLimits);
    if (!settled(v, from == ts::VectorFrom::Binary) || (v && !vector_holds(*v))) return false;
    if (v && from == ts::VectorFrom::Document) document = *v;
  }
  for (auto from : {ts::QueryFrom::To, ts::QueryFrom::Plain, ts::QueryFrom::Phrase, ts::QueryFrom::Web, ts::QueryFrom::Text,
                    ts::QueryFrom::Binary}) {
    auto q = ts::query(from, config, data, ts::Form::Value, kLimits);
    if (!settled(q, from == ts::QueryFrom::Binary) || (q && !query_holds(*q))) return false;
    if (!q || document.empty()) continue;
    if (auto matches = ts::matches(document, *q, kLimits); !matches && !too_deep(matches)) return false;
    if (!functions_hold(config, data, document, *q)) return false;
  }
  return true;
}

}  // namespace tsearch_fuzz

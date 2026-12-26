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
// or a hang. A value's text and binary forms read back as a value of the
// same text, and a value matches or not, without an error. Not its bytes:
// PostgreSQL's receive functions keep the words in the order they came. A
// query may nest too deep for a step after the one that made it (54001),
// sooner under a sanitizer, whose stack frames are larger.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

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

inline auto vector_holds(const std::string& value) -> bool {
  using enum ts::VectorFrom;
  constexpr auto kSimple = ts::Config::Simple;
  auto text = ts::vector(Value, kSimple, value, ts::Form::Text, kLimits);
  auto binary = ts::vector(Value, kSimple, value, ts::Form::Binary, kLimits);
  if (!text || !binary || ts::vector(Binary, kSimple, *binary, ts::Form::Text, kLimits) != *text) return false;
  auto again = ts::vector(Text, kSimple, *text, ts::Form::Text, kLimits);
  // tsvectorrecv takes a position of 0, whose text tsvectorin refuses.
  return again ? *again == *text : again.error().message.starts_with("wrong position info in tsvector");
}

template <typename T>
auto too_deep(const std::expected<T, ts::Failure>& r) -> bool {
  return !r && r.error().message == "stack depth limit exceeded";
}

inline auto query_holds(const std::string& value) -> bool {
  using enum ts::QueryFrom;
  constexpr auto kSimple = ts::Config::Simple;
  auto text = ts::query(Value, kSimple, value, ts::Form::Text, kLimits);
  if (!text) return too_deep(text);
  auto reads_back = [&](ts::QueryFrom from, const std::string& form) {
    auto again = ts::query(from, kSimple, form, ts::Form::Text, kLimits);
    return again ? *again == *text : too_deep(again);
  };
  auto binary = ts::query(Value, kSimple, value, ts::Form::Binary, kLimits);
  return binary && reads_back(Text, *text) && reads_back(Binary, *binary);
}

inline auto holds(ts::Config config, std::string_view data) -> bool {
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
  }
  return true;
}

}  // namespace tsearch_fuzz

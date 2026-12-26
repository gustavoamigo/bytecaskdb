// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// libFuzzer target: any bytes as a document, a search text and each type's
// text and binary form (tsearch_properties.h), under the configuration the
// first byte chooses. Built as fuzz_sql_jsonb_decode is.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>

import bytecask.sql.tsearch;

#include "bytecaskdb-sql-layer/tests/fuzz/tsearch_properties.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (size == 0) return 0;
  auto config = static_cast<bytecask::sql::tsearch::Config>(1 + data[0] % 29);
  if (!tsearch_fuzz::holds(config, std::string_view{reinterpret_cast<const char*>(data + 1), size - 1})) std::abort();
  return 0;
}

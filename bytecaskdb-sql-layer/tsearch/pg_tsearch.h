// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// pg_tsearch.h — PostgreSQL 17's text search as a C library
// (docs/text_search_design.md, *The analyzer*). Every call is independent:
// what it allocates, its result included, is one block of memory that
// pg_ts_free releases, and an error is a result, never a longjmp or an
// exception out of the call. Safe from any thread, whatever its stack's
// size; a result is freed by the thread that got it. sql/tsearch.cppm is the only caller.

#ifndef BYTECASK_SQL_PG_TSEARCH_H
#define BYTECASK_SQL_PG_TSEARCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The configurations are the ones PostgreSQL installs in pg_catalog, numbered
// from 1, which is `simple`. A number is this build's and is not stored.
enum { PG_TS_SIMPLE = 1 };

// Its name, or null for a number that is none's.
const char* pg_ts_config_name(int config);

// The forms a tsvector or a tsquery is given and taken in: its output and
// input syntax, its binary form, and its value, the bytes PostgreSQL stores
// for it after the length header, in the host's byte order. A value is one
// an earlier call gave, and is not checked.
enum pg_ts_form { PG_TS_TEXT, PG_TS_BINARY, PG_TS_VALUE };

// What a tsvector is made from: one of its forms, or a document, through
// to_tsvector.
enum pg_ts_vector_source {
  PG_TS_VECTOR_TEXT = PG_TS_TEXT,
  PG_TS_VECTOR_BINARY = PG_TS_BINARY,
  PG_TS_VECTOR_VALUE = PG_TS_VALUE,
  PG_TS_TO_TSVECTOR
};

// What a tsquery is made from: one of its forms, or a search text, through
// the function of that name.
enum pg_ts_query_source {
  PG_TS_QUERY_TEXT = PG_TS_TEXT,
  PG_TS_QUERY_BINARY = PG_TS_BINARY,
  PG_TS_QUERY_VALUE = PG_TS_VALUE,
  PG_TS_TO_TSQUERY,
  PG_TS_PLAINTO_TSQUERY,
  PG_TS_PHRASETO_TSQUERY,
  PG_TS_WEBSEARCH_TO_TSQUERY
};

// What bounds a call. Its functions may be null; they must return, by no
// exception and no longjmp.
struct pg_ts_limits {
  size_t max_bytes;                          // what it may allocate before it asks `grow`
  size_t (*grow)(void* arg, size_t wanted);  // the new bound; less than `wanted`, the most it needs now, stops it
  int (*interrupted)(void* arg);             // asked as it goes; other than 0 stops it
  void* arg;
};

enum pg_ts_outcome {
  PG_TS_DONE,
  PG_TS_FAILED,       // sqlstate and message say why
  PG_TS_OVER_BOUND,   // it would allocate more than its bound
  PG_TS_NO_MEMORY,    // malloc failed
  PG_TS_INTERRUPTED   // `interrupt` is what limits.interrupted returned
};

struct pg_ts_notice {
  const char* sqlstate;
  const char* message;
  const char* detail;  // may be null
  struct pg_ts_notice* next;
};

struct pg_ts_result {
  enum pg_ts_outcome outcome;
  int interrupt;
  const char* data;  // the value, in the form asked for
  size_t size;
  bool matches;      // pg_ts_match's
  char sqlstate[6];
  const char* message;
  const char* detail;  // may be null
  const char* hint;    // may be null
  const struct pg_ts_notice* notices;
  void* memory;
};

// `config` is read for a document or a search text alone. `data` may be any
// bytes, but for a value: text that is no UTF-8 or holds a NUL is an error.
struct pg_ts_result pg_ts_vector(struct pg_ts_limits limits, enum pg_ts_vector_source from, int config, const char* data,
                                 size_t size, enum pg_ts_form as);
struct pg_ts_result pg_ts_query(struct pg_ts_limits limits, enum pg_ts_query_source from, int config, const char* data,
                                size_t size, enum pg_ts_form as);

// `tsvector @@ tsquery`, of two values.
struct pg_ts_result pg_ts_match(struct pg_ts_limits limits, const char* vector, size_t vector_size, const char* query,
                                size_t query_size);

void pg_ts_free(struct pg_ts_result* result);

#ifdef __cplusplus
}
#endif

#endif

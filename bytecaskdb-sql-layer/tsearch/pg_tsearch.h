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
// for it after the length header, in the host's byte order. Equal values are
// equal bytes. A value is one an earlier call gave, and is not checked
// (pg_ts_is_vector and pg_ts_is_query check bytes read back from a file).
//
// PG_TS_EXACT is given alone, and read as PG_TS_TEXT: a text that reads back
// to the same value. The output syntax of a tsquery is not one: it leaves out
// the parentheses of a | (b | c).
enum pg_ts_form { PG_TS_TEXT, PG_TS_BINARY, PG_TS_VALUE, PG_TS_EXACT };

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

// The bytes of one argument.
struct pg_ts_bytes {
  const char* data;
  size_t size;
};

// PostgreSQL's functions and operators over tsvectors and tsqueries, and
// which of pg_ts_arguments each reads. A tsvector or a tsquery is a value,
// and one they give is given as one.
enum pg_ts_function {
  PG_TS_STRIP,         // strip(first)
  PG_TS_LENGTH,        // length(first): `number`
  PG_TS_SETWEIGHT,     // setweight(first, weight)
  PG_TS_SETWEIGHT_OF,  // setweight(first, weight, strings)
  PG_TS_CONCAT,        // first || second, of tsvectors
  PG_TS_NUMNODE,       // numnode(first): `number`
  PG_TS_QUERYTREE,     // querytree(first): a text
  PG_TS_AND,           // first && second
  PG_TS_OR,            // first || second, of tsqueries
  PG_TS_NOT,           // !! first
  PG_TS_PHRASE,        // tsquery_phrase(first, second, number)
  PG_TS_RANK,          // ts_rank(weights, first, second, number): `rank`
  PG_TS_RANK_CD,       // ts_rank_cd(weights, first, second, number): `rank`
  PG_TS_HEADLINE,      // ts_headline(config, text, first, options): a text
  PG_TS_STRINGS_TO_TSVECTOR  // to_tsvector(config, jsonb), of the strings the jsonb holds, in its order
};

// ts_rank's array of weights, for D, C, B and A: PostgreSQL's checks of one
// ask how many dimensions it has and whether it holds a NULL.
struct pg_ts_weights {
  const float* data;
  int count;
  int dimensions;
  bool nulls;
};

struct pg_ts_arguments {
  struct pg_ts_bytes first;
  struct pg_ts_bytes second;
  struct pg_ts_bytes text;
  struct pg_ts_bytes options;  // null data: none
  const struct pg_ts_bytes* strings;
  size_t string_count;
  struct pg_ts_weights weights;
  int config;
  int number;
  char weight;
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
  bool matches;      // pg_ts_match's and pg_ts_is_query's
  int number;
  float rank;
  char sqlstate[6];
  const char* message;
  const char* detail;  // may be null
  const char* hint;    // may be null
  const struct pg_ts_notice* notices;
  void* memory;
};

// `config` is read for a document or a search text alone. `data` may be any
// bytes, but for a value: text that is no UTF-8 or holds a NUL is an error,
// here and in pg_ts_arguments.
struct pg_ts_result pg_ts_vector(struct pg_ts_limits limits, enum pg_ts_vector_source from, int config, const char* data,
                                 size_t size, enum pg_ts_form as);
struct pg_ts_result pg_ts_query(struct pg_ts_limits limits, enum pg_ts_query_source from, int config, const char* data,
                                size_t size, enum pg_ts_form as);

// Whether any bytes are a value one of these calls gives: what a function
// taking a value relies on. Bytes from a file may not be.
bool pg_ts_is_vector(const char* data, size_t size);
struct pg_ts_result pg_ts_is_query(struct pg_ts_limits limits, const char* data, size_t size);  // `matches`

// `tsvector @@ tsquery`, of two values.
struct pg_ts_result pg_ts_match(struct pg_ts_limits limits, const char* vector, size_t vector_size, const char* query,
                                size_t query_size);

struct pg_ts_result pg_ts_call(struct pg_ts_limits limits, enum pg_ts_function function, const struct pg_ts_arguments* args);

void pg_ts_free(struct pg_ts_result* result);

#ifdef __cplusplus
}
#endif

#endif

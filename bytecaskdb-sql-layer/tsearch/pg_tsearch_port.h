// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// pg_tsearch_port.h — included ahead of every one of PostgreSQL's text
// search files, which are compiled unmodified, but for four places (the
// package postgresql_tsearch, in xmake.lua). It points what they ask of
// the server at pg_tsearch.c instead: the stack check and the interrupt
// check, which libpg_query's runtime leaves out; allocation, which is
// bounded; and character classes and case, which come from PostgreSQL's
// Unicode tables with the C.UTF-8 rules, never from the host's locale
// (docs/text_search_design.md, *Characters: C.UTF-8*).

#ifndef BYTECASK_SQL_PG_TSEARCH_PORT_H
#define BYTECASK_SQL_PG_TSEARCH_PORT_H

#include "postgres.h"

#include <ctype.h>
#include <wctype.h>

#include "miscadmin.h"

void pg_ts_check_stack(void);
void pg_ts_check_interrupts(void);
void *pg_ts_palloc(Size size);
void *pg_ts_palloc0(Size size);
void *pg_ts_repalloc(void *pointer, Size size);
char *pg_ts_pstrdup(const char *in);

// The runtime's own, which the macros below hide.
static inline void *runtime_palloc(Size size) { return palloc(size); }
static inline void *runtime_palloc0(Size size) { return palloc0(size); }
static inline void *runtime_repalloc(void *pointer, Size size) { return repalloc(pointer, size); }
static inline char *runtime_pstrdup(const char *in) { return pstrdup(in); }

#define check_stack_depth pg_ts_check_stack
#undef CHECK_FOR_INTERRUPTS
#define CHECK_FOR_INTERRUPTS() pg_ts_check_interrupts()
#define palloc pg_ts_palloc
#define palloc0 pg_ts_palloc0
#define repalloc pg_ts_repalloc
#define pstrdup pg_ts_pstrdup

int pg_ts_is_alpha(unsigned c);
int pg_ts_is_alnum(unsigned c);
int pg_ts_is_digit(unsigned c);
int pg_ts_is_print(unsigned c);
int pg_ts_is_space(unsigned c);
int pg_ts_is_xdigit(unsigned c);
unsigned pg_ts_lower(unsigned c);

#undef isalnum
#undef isalpha
#undef isdigit
#undef isprint
#undef isspace
#undef isxdigit
#undef tolower
#undef iswalnum
#undef iswalpha
#undef iswdigit
#undef iswprint
#undef iswspace
#undef iswxdigit
#undef towlower
#define isalnum(c) pg_ts_is_alnum((unsigned) (c))
#define isalpha(c) pg_ts_is_alpha((unsigned) (c))
#define isdigit(c) pg_ts_is_digit((unsigned) (c))
#define isprint(c) pg_ts_is_print((unsigned) (c))
#define isspace(c) pg_ts_is_space((unsigned) (c))
#define isxdigit(c) pg_ts_is_xdigit((unsigned) (c))
#define tolower(c) ((int) pg_ts_lower((unsigned) (c)))
#define iswalnum(c) pg_ts_is_alnum((unsigned) (c))
#define iswalpha(c) pg_ts_is_alpha((unsigned) (c))
#define iswdigit(c) pg_ts_is_digit((unsigned) (c))
#define iswprint(c) pg_ts_is_print((unsigned) (c))
#define iswspace(c) pg_ts_is_space((unsigned) (c))
#define iswxdigit(c) pg_ts_is_xdigit((unsigned) (c))
#define towlower(c) ((wint_t) pg_ts_lower((unsigned) (c)))

#endif

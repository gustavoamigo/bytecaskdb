// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// pg_tsearch_absent.c — the server functions that PostgreSQL's text search
// files name in functions the layer never calls: triggers, ts_headline of
// JSON, ts_stat, ts_parse, unnest, JSON documents and dictionary files. The files are
// compiled whole, so the names must link. Each fails if it is ever reached.

#include "postgres.h"

#define ABSENT(name)                                               \
  pg_noreturn void name(void);                                     \
  void name(void) { elog(ERROR, "%s is not part of the layer", #name); }

#undef pg_noreturn
#define pg_noreturn _Noreturn

ABSENT(AllocateFile)
ABSENT(BuildTupleFromCStrings)
ABSENT(CreateTemplateTupleDesc)
ABSENT(FreeFile)
ABSENT(HeapTupleHeaderGetDatum)
ABSENT(IsBinaryCoercible)
ABSENT(OidFunctionCall1Coll)
ABSENT(SPI_connect)
ABSENT(SPI_cursor_close)
ABSENT(SPI_cursor_fetch)
ABSENT(SPI_cursor_open)
ABSENT(SPI_finish)
ABSENT(SPI_fnumber)
ABSENT(SPI_freeplan)
ABSENT(SPI_freetuptable)
ABSENT(SPI_getbinval)
ABSENT(SPI_gettypeid)
ABSENT(SPI_prepare)
ABSENT(TupleDescGetAttInMetadata)
ABSENT(TupleDescInitEntry)
ABSENT(construct_array_builtin)
ABSENT(end_MultiFuncCall)
ABSENT(get_call_result_type)
ABSENT(get_ts_config_oid)
ABSENT(get_ts_parser_oid)
ABSENT(heap_form_tuple)
ABSENT(heap_modify_tuple_by_cols)
ABSENT(init_MultiFuncCall)
ABSENT(iterate_json_values)
ABSENT(parse_jsonb_index_flags)
ABSENT(per_MultiFuncCall)
ABSENT(pg_any_to_server)
ABSENT(pg_get_line_buf)
ABSENT(stringToQualifiedNameList)
ABSENT(textToQualifiedNameList)
ABSENT(transform_json_string_values)
ABSENT(transform_jsonb_string_values)

uint64 SPI_processed = 0;
void* SPI_tuptable = NULL;

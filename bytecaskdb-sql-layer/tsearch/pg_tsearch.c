// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// pg_tsearch.c — what PostgreSQL's text search files ask of a server, and
// the calls of pg_tsearch.h over them (docs/text_search_design.md, *The
// analyzer*). The runtime beneath is libpg_query's: memory contexts, errors
// and encodings, each thread its own. What the files read from the catalog
// in a server (the parser, the dictionaries and the configurations) is
// here as constant tables, so nothing is filled in on first use and threads
// share nothing they write.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE  // pthread_getattr_np
#endif

#include "pg_tsearch_port.h"

#include "pg_tsearch.h"

#include <pthread.h>

#include "common/unicode_case.h"
#include "common/unicode_category.h"
#include "fmgr.h"
#include "libpq/pqformat.h"
#include "mb/pg_wchar.h"
#include "tsearch/ts_cache.h"
#include "tsearch/ts_locale.h"
#include "tsearch/ts_public.h"
#include "tsearch/ts_utils.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/guc.h"
#include "utils/jsonfuncs.h"
#include "utils/memutils.h"
#include "utils/pg_locale.h"
#include "varatt.h"

#include "libstemmer/header.h"

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "a tsvector's value is stored in the host's byte order, which must be little-endian"
#endif

void pg_query_init(void);  // libpg_query's: sets a thread's runtime up once

// ------------------------------------------------------------ the call in hand

// What a call's recursion may use of the stack: half of PostgreSQL's own
// max_stack_depth default, or less on a thread whose stack has less left.
// The rest, a quarter of that maximum where there is as much, is for the
// functions that call pg_ts_check_stack and the ones they call.
enum { kMaxStackBytes = 1024 * 1024, kStackMargin = kMaxStackBytes / 4 };

// The languages PostgreSQL's snowball_create.pl makes a dictionary and a
// configuration of, in its order, and the language whose dictionary their
// ASCII words go to.
#define LANGUAGES(X)         \
  X(arabic, arabic)          \
  X(armenian, armenian)      \
  X(basque, basque)          \
  X(catalan, catalan)        \
  X(danish, danish)          \
  X(dutch, dutch)            \
  X(english, english)        \
  X(finnish, finnish)        \
  X(french, french)          \
  X(german, german)          \
  X(greek, greek)            \
  X(hindi, english)          \
  X(hungarian, hungarian)    \
  X(indonesian, indonesian)  \
  X(irish, irish)            \
  X(italian, italian)        \
  X(lithuanian, lithuanian)  \
  X(nepali, nepali)          \
  X(norwegian, norwegian)    \
  X(portuguese, portuguese)  \
  X(romanian, romanian)      \
  X(russian, english)        \
  X(serbian, serbian)        \
  X(spanish, spanish)        \
  X(swedish, swedish)        \
  X(tamil, tamil)            \
  X(turkish, turkish)        \
  X(yiddish, yiddish)

#define LANGUAGE_NUMBER(name, ascii) k_##name,
enum { LANGUAGES(LANGUAGE_NUMBER) kLanguages };

// TLS: scratch — the call this thread is in, reset as each one starts.
static _Thread_local struct {
  struct pg_ts_limits limits;
  struct pg_ts_result result;
  struct pg_ts_notice** next_notice;
  struct SN_env* stemmers[kLanguages];  // made on first use, in the call's memory
  const char* stack_base;
  ptrdiff_t stack_bytes;
  unsigned allocations;
} call;

// TLS: process — this thread's own stack, read once: its lowest address and
// its size, 0 where the system does not say.
static _Thread_local struct {
  bool read;
  const char* low;
  size_t size;
} thread_stack;

static void read_thread_stack(void) {
  thread_stack.read = true;
#if defined(__APPLE__)
  thread_stack.size = pthread_get_stacksize_np(pthread_self());
  thread_stack.low = (const char*)pthread_get_stackaddr_np(pthread_self()) - thread_stack.size;
#elif defined(__linux__)
  pthread_attr_t attributes;
  void* low = NULL;
  size_t size = 0;
  if (pthread_getattr_np(pthread_self(), &attributes) != 0) return;
  if (pthread_attr_getstack(&attributes, &low, &size) == 0) {
    thread_stack.low = low;
    thread_stack.size = size;
  }
  pthread_attr_destroy(&attributes);
#endif
}

// What the recursion below `base` may use. A frame outside the thread's own
// stack is a coroutine's, whose size nothing tells.
static ptrdiff_t stack_allowance(const char* base) {
  if (!thread_stack.read) read_thread_stack();
  if (base < thread_stack.low || base >= thread_stack.low + thread_stack.size) return kMaxStackBytes;
  ptrdiff_t left = base - thread_stack.low;
  ptrdiff_t margin = Min(left / 2, kStackMargin);
  return Min(left - margin, kMaxStackBytes);
}

// Every allocation passes here, so it also asks for interrupts now and
// then: a long tsquery's parser copies its whole operand list for each
// operand, a quadratic loop in which PostgreSQL cannot be cancelled.
static void before_allocating(Size size) {
  if (++call.allocations % 64 == 0) pg_ts_check_interrupts();
  if (size > MaxAllocHugeSize) size = MaxAllocHugeSize;  // so that the sum does not wrap
  Size wanted = CurrentMemoryContext->mem_allocated + size;
  if (wanted > call.limits.max_bytes && call.limits.grow != NULL) {
    call.limits.max_bytes = call.limits.grow(call.limits.arg, wanted);
  }
  if (wanted <= call.limits.max_bytes) return;
  call.result.outcome = PG_TS_OVER_BOUND;
  ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("out of memory")));
}

void* pg_ts_palloc(Size size) {
  before_allocating(size);
  return runtime_palloc(size);
}

void* pg_ts_palloc0(Size size) {
  before_allocating(size);
  return runtime_palloc0(size);
}

void* pg_ts_repalloc(void* pointer, Size size) {
  before_allocating(size);
  return runtime_repalloc(pointer, size);
}

// Of the runtime's own functions that allocate, the one the parser of
// ts_headline's options calls for each of them.
char* pg_ts_pstrdup(const char* in) {
  before_allocating(strlen(in) + 1);
  return runtime_pstrdup(in);
}

void pg_ts_check_stack(void) {
  const char* here = __builtin_frame_address(0);
  ptrdiff_t used = call.stack_base - here;
  if (used < call.stack_bytes && used > -call.stack_bytes) return;
  ereport(ERROR, (errcode(ERRCODE_STATEMENT_TOO_COMPLEX), errmsg("stack depth limit exceeded")));
}

void pg_ts_check_interrupts(void) {
  if (call.limits.interrupted == NULL) return;
  int why = call.limits.interrupted(call.limits.arg);
  if (why == 0) return;
  call.result.outcome = PG_TS_INTERRUPTED;
  call.result.interrupt = why;
  ereport(ERROR, (errcode(ERRCODE_QUERY_CANCELED), errmsg("interrupted")));
}

static void write_sqlstate(int code, char* out) {
  for (int i = 0; i < 5; ++i, code >>= 6) out[i] = (char)PGUNSIXBIT(code);
  out[5] = '\0';
}

// libpg_query's emit_log_hook: a NOTICE joins the call's result and is
// written to no log.
static void keep_notice(ErrorData* e) {
  MemoryContext before = MemoryContextSwitchTo(call.result.memory);
  struct pg_ts_notice* n = palloc0(sizeof *n);
  char* state = palloc(6);
  write_sqlstate(e->sqlerrcode, state);
  n->sqlstate = state;
  n->message = pstrdup(e->message);
  if (e->detail != NULL) n->detail = pstrdup(e->detail);
  *call.next_notice = n;
  call.next_notice = &n->next;
  MemoryContextSwitchTo(before);
  e->output_to_server = false;
}

// The error raised, as the call's result. Copying it allocates, and it may
// quote a text of any size: one the memory for that is refused is
// PG_TS_NO_MEMORY.
static void keep_error(void) {
  PG_TRY();
  {
    MemoryContextSwitchTo(call.result.memory);
    ErrorData* e = CopyErrorData();
    if (call.result.outcome == PG_TS_DONE) call.result.outcome = PG_TS_FAILED;
    write_sqlstate(e->sqlerrcode, call.result.sqlstate);
    call.result.message = e->message;
    call.result.detail = e->detail;
    call.result.hint = e->hint;
  }
  PG_CATCH();
  {
    if (call.result.outcome == PG_TS_DONE) call.result.outcome = PG_TS_NO_MEMORY;
  }
  PG_END_TRY();
}

typedef void (*Work)(const void* arg);

// Runs `work` in a memory context of its own, which the result keeps; an
// error it raises ends it and becomes the result.
static struct pg_ts_result run(struct pg_ts_limits limits, Work work, const void* arg) {
  pg_query_init();
  memset(&call, 0, sizeof call);
  call.limits = limits;
  call.next_notice = (struct pg_ts_notice**)&call.result.notices;
  call.stack_base = __builtin_frame_address(0);
  call.stack_bytes = stack_allowance(call.stack_base);

  MemoryContext outer = CurrentMemoryContext;
  emit_log_hook_type outer_hook = emit_log_hook;
  int outer_level = log_min_messages;
  emit_log_hook = keep_notice;
  log_min_messages = NOTICE;
  PG_TRY();
  {
    // Blocks of 256 KB at most: what the context holds then stays close to
    // what before_allocating lets in.
    call.result.memory = AllocSetContextCreate(TopMemoryContext, "text search", ALLOCSET_DEFAULT_MINSIZE,
                                               ALLOCSET_DEFAULT_INITSIZE, 256 * 1024);
    MemoryContextSwitchTo(call.result.memory);
    work(arg);
  }
  PG_CATCH();
  {
    call.result.data = NULL;
    call.result.size = 0;
    if (geterrcode() != ERRCODE_OUT_OF_MEMORY) {
      keep_error();
    } else if (call.result.outcome == PG_TS_DONE) {
      call.result.outcome = PG_TS_NO_MEMORY;
    }
    FlushErrorState();
  }
  PG_END_TRY();
  MemoryContextSwitchTo(outer);
  emit_log_hook = outer_hook;
  log_min_messages = outer_level;
  return call.result;
}

void pg_ts_free(struct pg_ts_result* result) {
  if (result->memory != NULL) MemoryContextDelete(result->memory);
  result->memory = NULL;
}

// ------------------------------------------------------------------- the calls

struct Source {
  int from;
  int config;
  const char* data;
  size_t size;
  enum pg_ts_form as;
};

// PostgreSQL's functions read text as valid UTF-8, unchecked.
static void check_text(const char* data, size_t size) {
  if (size > MaxAllocSize - VARHDRSZ) {
    ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("a text of %zu bytes is too large for text search", size)));
  }
  pg_verify_mbstr(PG_UTF8, data, (int)size, false);
}

static Datum cstring_of(const struct Source* s) {
  char* copy = palloc(s->size + 1);
  if (s->size > 0) memcpy(copy, s->data, s->size);  // an empty text may be at no address
  copy[s->size] = '\0';
  return CStringGetDatum(copy);
}

// A binary form, read whole.
static Datum received(PGFunction receive, const struct Source* s) {
  if (s->size > MaxAllocSize - 1) {
    ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("a binary value of %zu bytes is too large for text search", s->size)));
  }
  StringInfoData message;
  message.data = DatumGetCString(cstring_of(s));
  message.len = (int)s->size;
  message.maxlen = message.len + 1;
  message.cursor = 0;
  Datum value = DirectFunctionCall1(receive, PointerGetDatum(&message));
  if (message.cursor != message.len) {
    ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION), errmsg("incorrect binary data format")));
  }
  return value;
}

// The varlena of a text, or of a value: its bytes after a length header,
// aligned.
static Datum varlena_of(const char* data, size_t size) {
  return PointerGetDatum(cstring_to_text_with_len(data, (int)size));
}

static Datum text_of(struct pg_ts_bytes text) {
  check_text(text.data, text.size);
  return varlena_of(text.data, text.size);
}

static Datum input(PGFunction in, const struct Source* s) {
  check_text(s->data, s->size);
  return DirectFunctionCall1(in, cstring_of(s));
}

static Datum analyzed(PGFunction function, const struct Source* s) {
  return DirectFunctionCall2(function, ObjectIdGetDatum((Oid)s->config), text_of((struct pg_ts_bytes){s->data, s->size}));
}

// A tsvector that has the one layout the others here give, tsvectorin's:
// tsvectorrecv keeps the words where they came, and twice if they came twice.
static Datum received_vector(const struct Source* s) {
  return DirectFunctionCall1(tsvectorin, DirectFunctionCall1(tsvectorout, received(tsvectorrecv, s)));
}

static Datum vector_of(const struct Source* s) {
  switch ((enum pg_ts_vector_source)s->from) {
    case PG_TS_VECTOR_TEXT: return input(tsvectorin, s);
    case PG_TS_VECTOR_BINARY: return received_vector(s);
    case PG_TS_VECTOR_VALUE: return varlena_of(s->data, s->size);
    case PG_TS_TO_TSVECTOR: return analyzed(to_tsvector_byid, s);
  }
  elog(ERROR, "unknown source of a tsvector: %d", s->from);
}

static Datum query_of(const struct Source* s) {
  switch ((enum pg_ts_query_source)s->from) {
    case PG_TS_QUERY_TEXT: return input(tsqueryin, s);
    case PG_TS_QUERY_BINARY: return received(tsqueryrecv, s);
    case PG_TS_QUERY_VALUE: return varlena_of(s->data, s->size);
    case PG_TS_TO_TSQUERY: return analyzed(to_tsquery_byid, s);
    case PG_TS_PLAINTO_TSQUERY: return analyzed(plainto_tsquery_byid, s);
    case PG_TS_PHRASETO_TSQUERY: return analyzed(phraseto_tsquery_byid, s);
    case PG_TS_WEBSEARCH_TO_TSQUERY: return analyzed(websearch_to_tsquery_byid, s);
  }
  elog(ERROR, "unknown source of a tsquery: %d", s->from);
}

static void give(Datum value, enum pg_ts_form as, PGFunction out, PGFunction send) {
  switch (as) {
    case PG_TS_TEXT:
    case PG_TS_EXACT:
      call.result.data = DatumGetCString(DirectFunctionCall1(out, value));
      call.result.size = strlen(call.result.data);
      return;
    case PG_TS_BINARY: value = DirectFunctionCall1(send, value); break;
    case PG_TS_VALUE: break;
  }
  call.result.data = VARDATA_ANY(DatumGetPointer(value));
  call.result.size = VARSIZE_ANY_EXHDR(DatumGetPointer(value));
}

static void make_vector(const void* arg) {
  const struct Source* s = arg;
  give(vector_of(s), s->as, tsvectorout, tsvectorsend);
}

// PostgreSQL adds up the distances on both sides of a stop word it drops, past
// the most tsqueryin takes, or past an int16. Every tsquery here has a text
// that reads back (PG_TS_EXACT), so such a one is the error tsqueryin gives.
static void check_distances(TSQuery query) {
  const QueryItem* items = GETQUERY(query);
  for (int32 i = 0; i < query->size; ++i) {
    const QueryOperator* op = &items[i].qoperator;
    if (items[i].type == QI_OPR && op->oper == OP_PHRASE && (op->distance < 0 || op->distance > MAXENTRYPOS)) {
      ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                      errmsg("distance in phrase operator must be an integer value between zero and %d inclusive", MAXENTRYPOS)));
    }
  }
}

// The one layout of a tsquery here, so that equal queries are equal bytes:
// the operands' strings in the order the query's text has them, which is the
// items' from the last to the first, and 0 in every bit that says nothing.
// PostgreSQL's functions leave the strings in the order they came to them;
// tsqueryin's is this one, so a text it takes has offsets that fit.
static TSQuery laid_out(TSQuery query) {
  const QueryItem* items = GETQUERY(query);
  const char* strings = GETOPERAND(query);
  Size string_bytes = 0;
  for (int32 i = 0; i < query->size; ++i) {
    if (items[i].type == QI_VAL) string_bytes += items[i].qoperand.length + 1;
  }
  Size size = COMPUTESIZE((Size)query->size, string_bytes);
  TSQuery out = palloc0(size);
  SET_VARSIZE(out, size);
  out->size = query->size;
  char* to = GETOPERAND(out);
  for (int32 i = query->size - 1; i >= 0; --i) {
    QueryItem* item = GETQUERY(out) + i;
    item->type = items[i].type;
    if (item->type == QI_VAL) {
      const QueryOperand* from = &items[i].qoperand;
      if (to - GETOPERAND(out) > MAXSTRPOS) {
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("tsquery is too large")));
      }
      item->qoperand.weight = from->weight;
      item->qoperand.prefix = from->prefix;
      item->qoperand.valcrc = from->valcrc;
      item->qoperand.length = from->length;
      item->qoperand.distance = (uint32)(to - GETOPERAND(out));
      memcpy(to, strings + from->distance, from->length + 1);
      to += from->length + 1;
    } else {
      const QueryOperator* from = &items[i].qoperator;
      item->qoperator.oper = from->oper;
      item->qoperator.distance = from->oper == OP_PHRASE ? from->distance : 0;
      item->qoperator.left = from->oper == OP_NOT ? 1 : from->left;
    }
  }
  return out;
}

static void write_operand(StringInfo out, const QueryOperand* operand, const char* strings) {
  appendStringInfoCharMacro(out, '\'');
  for (const char* s = strings + operand->distance; *s != '\0'; ++s) {
    if (*s == '\'' || *s == '\\') appendStringInfoCharMacro(out, *s);
    appendStringInfoCharMacro(out, *s);
  }
  appendStringInfoCharMacro(out, '\'');
  if (operand->weight == 0 && !operand->prefix) return;
  appendStringInfoCharMacro(out, ':');
  if (operand->prefix) appendStringInfoCharMacro(out, '*');
  for (int weight = 3; weight >= 0; --weight) {
    if (operand->weight & (1 << weight)) appendStringInfoCharMacro(out, "DCBA"[weight]);
  }
}

// How many operators tsqueryin holds at once in one pair of parentheses,
// each waiting for its right operand (tsquery.c, STACKDEPTH).
enum { kOperatorsWaiting = 32 };

// The query whose first item is `item`, as PG_TS_EXACT: the fewest
// parentheses tsqueryin reads the same query back from, so it reads the text
// of any query it read before. tsqueryout's text leaves out more: a | (b | c)
// it writes as a | b | c, which reads back as (a | b) | c, and an operand of
// 33 NOTs without a pair in between, which tsqueryin refuses. `waiting` is how
// many operators before this one wait for it in the same parentheses.
static void write_exact(StringInfo out, const QueryItem* item, const char* strings, int waiting);

static void write_exact_operand(StringInfo out, const QueryItem* item, const char* strings, int waiting, bool parentheses) {
  if (item->type == QI_OPR && (parentheses || waiting == kOperatorsWaiting)) {
    appendStringInfoCharMacro(out, '(');
    write_exact(out, item, strings, 0);
    appendStringInfoCharMacro(out, ')');
  } else {
    write_exact(out, item, strings, waiting);
  }
}

static void write_exact(StringInfo out, const QueryItem* item, const char* strings, int waiting) {
  check_stack_depth();
  if (item->type == QI_VAL) {
    write_operand(out, &item->qoperand, strings);
    return;
  }
  const QueryOperator* op = &item->qoperator;
  if (op->oper != OP_NOT) {
    const QueryItem* left = item + op->left;
    write_exact_operand(out, left, strings, waiting, left->type == QI_OPR && QO_PRIORITY(left) < QO_PRIORITY(op));
  }
  switch (op->oper) {
    case OP_NOT: appendStringInfoCharMacro(out, '!'); break;
    case OP_AND: appendStringInfoString(out, " & "); break;
    case OP_OR: appendStringInfoString(out, " | "); break;
    case OP_PHRASE: appendStringInfo(out, " <%d> ", op->distance); break;
    default: elog(ERROR, "unrecognized operator type: %d", op->oper);
  }
  // Of two operators of one priority the left one is read first, but for NOT.
  const QueryItem* right = item + 1;
  write_exact_operand(out, right, strings, waiting + 1,
                      right->type == QI_OPR && QO_PRIORITY(right) <= QO_PRIORITY(op) && right->qoperator.oper != OP_NOT);
}

static void give_exact(TSQuery query) {
  StringInfoData out;
  initStringInfo(&out);
  if (query->size > 0) write_exact(&out, GETQUERY(query), GETOPERAND(query), 0);
  call.result.data = out.data;
  call.result.size = (size_t)out.len;
}

// A tsquery made here, in the form asked for.
static void give_query(Datum made, enum pg_ts_form as) {
  TSQuery query = DatumGetTSQuery(made);
  check_distances(query);
  if (as == PG_TS_EXACT) {
    give_exact(query);
  } else {
    give(as == PG_TS_VALUE ? PointerGetDatum(laid_out(query)) : made, as, tsqueryout, tsquerysend);
  }
}

static void make_query(const void* arg) {
  const struct Source* s = arg;
  give_query(query_of(s), s->as);
}

// Whether `size` bytes are an int32 count, `count`'s, and as many items after it.
static bool holds_items(const char* data, size_t size, size_t item, int32* count) {
  if (size < sizeof *count) return false;
  memcpy(count, data, sizeof *count);
  return *count >= 0 && (size - sizeof *count) / item >= (size_t)*count;
}

// Whether they are tsvectorin's layout of words in order, their positions in
// order and none 0. That a word is UTF-8 is not looked at.
bool pg_ts_is_vector(const char* data, size_t size) {
  int32 count;
  if (!holds_items(data, size, sizeof(WordEntry), &count)) return false;
  const char* entries = data + sizeof count;
  const char* strings = entries + (size_t)count * sizeof(WordEntry);
  const size_t string_bytes = (size_t)(data + size - strings);
  size_t at = 0;
  WordEntry before = {0};
  for (int32 i = 0; i < count; ++i) {
    WordEntry e;
    memcpy(&e, entries + (size_t)i * sizeof e, sizeof e);
    if (e.pos != at || e.len == 0 || e.len > string_bytes - at) return false;
    if (i > 0 && tsCompareString((char*)strings + before.pos, before.len, (char*)strings + e.pos, e.len, false) >= 0) return false;
    before = e;
    at += e.len;
    if (!e.haspos) continue;
    if (at != SHORTALIGN(at) && (at == string_bytes || strings[at++] != '\0')) return false;
    uint16 positions;
    if (string_bytes - at < sizeof positions) return false;
    memcpy(&positions, strings + at, sizeof positions);
    at += sizeof positions;
    if (positions == 0 || positions > MAXNUMPOS || (string_bytes - at) / sizeof(WordEntryPos) < positions) return false;
    for (int last = 0; positions > 0; --positions, at += sizeof(WordEntryPos)) {
      WordEntryPos p;
      memcpy(&p, strings + at, sizeof p);
      if (WEP_GETPOS(p) <= last) return false;
      last = WEP_GETPOS(p);
    }
  }
  return at == string_bytes;
}

struct Bytes {
  const char* data;
  size_t size;
};

// Whether the bytes of a QueryItem are one laid_out writes, by its type, its
// flags and the bytes no field has: looked at before they are read as fields,
// since a `bool` of another byte is not a value.
static bool is_item(const char* bytes) {
  unsigned char b[sizeof(QueryItem)];
  memcpy(b, bytes, sizeof b);
  if (b[0] == QI_VAL) return b[offsetof(QueryOperand, weight)] <= 0xF && b[offsetof(QueryOperand, prefix)] <= 1 && b[3] == 0;
  return b[0] == QI_OPR && b[8] == 0 && b[9] == 0 && b[10] == 0 && b[11] == 0;
}
_Static_assert(sizeof(QueryItem) == 12 && offsetof(QueryOperand, prefix) == 2 && offsetof(QueryOperand, valcrc) == 4 &&
                   offsetof(QueryOperator, left) == 4 && sizeof(QueryOperator) == 8,
               "the unused bytes of a QueryItem are the ones is_item looks at");

// Whether they are laid_out's: its items in prefix order, each operator's
// left operand where the right one ends. That a word is UTF-8, and its CRC, is
// not looked at.
static bool is_query(const char* data, size_t size) {
  int32 count;
  if (!holds_items(data, size, sizeof(QueryItem), &count)) return false;
  if (count == 0) return size == sizeof count;
  for (int32 i = 0; i < count; ++i) {
    if (!is_item(data + sizeof count + (size_t)i * sizeof(QueryItem))) return false;
  }
  const QueryItem* items = palloc((Size)count * sizeof *items);
  memcpy((void*)items, data + sizeof count, (size_t)count * sizeof *items);
  const char* strings = data + sizeof count + (size_t)count * sizeof *items;
  const size_t string_bytes = (size_t)(data + size - strings);
  size_t at = 0;
  for (int32 i = count - 1; i >= 0; --i) {
    if (items[i].type != QI_VAL) continue;
    const QueryOperand* operand = &items[i].qoperand;
    if (operand->distance != at || operand->length == 0 || operand->length >= string_bytes - at) return false;
    if (memchr(strings + at, '\0', operand->length + 1) != strings + at + operand->length) return false;
    at += operand->length + 1;
  }
  if (at != string_bytes) return false;
  int32* extent = palloc((Size)count * sizeof *extent);  // the items of the query that starts at each
  for (int32 i = count - 1; i >= 0; --i) {
    extent[i] = 1;
    if (items[i].type == QI_VAL) continue;
    const QueryOperator* op = &items[i].qoperator;
    if (i + 1 == count) return false;
    extent[i] += extent[i + 1];
    if (op->distance < 0 || op->distance > (op->oper == OP_PHRASE ? MAXENTRYPOS : 0)) return false;
    if (op->oper == OP_NOT) {
      if (op->left != 1) return false;
      continue;
    }
    if (op->oper != OP_AND && op->oper != OP_OR && op->oper != OP_PHRASE) return false;
    if (op->left != (uint32)extent[i] || extent[i] >= count - i) return false;
    extent[i] += extent[i + extent[i]];
  }
  return extent[0] == count;
}

static void check_query(const void* arg) {
  const struct Bytes* bytes = arg;
  call.result.matches = is_query(bytes->data, bytes->size);
}

struct pg_ts_result pg_ts_is_query(struct pg_ts_limits limits, const char* data, size_t size) {
  const struct Bytes bytes = {.data = data, .size = size};
  return run(limits, check_query, &bytes);
}

struct Match {
  const char* vector;
  size_t vector_size;
  const char* query;
  size_t query_size;
};

static void match(const void* arg) {
  const struct Match* m = arg;
  call.result.matches = DatumGetBool(
      DirectFunctionCall2(ts_match_vq, varlena_of(m->vector, m->vector_size), varlena_of(m->query, m->query_size)));
}

// A list of strings, where a PostgreSQL function takes an array of text or a
// jsonb: the function passes it on unread to deconstruct_array_builtin or
// iterate_jsonb_values, which are below.
struct Strings {
  int32 header;  // a varlena's, as the function reads it before
  const struct pg_ts_bytes* data;
  size_t count;
};

static Datum strings_of(const struct pg_ts_arguments* a) {
  struct Strings* strings = palloc(sizeof *strings);
  SET_VARSIZE(strings, sizeof *strings);
  strings->data = a->strings;
  strings->count = a->string_count;
  return PointerGetDatum(strings);
}

void deconstruct_array_builtin(ArrayType* array, Oid element, Datum** elements, bool** nulls, int* count) {
  (void)element;
  const struct Strings* strings = (const struct Strings*)array;
  if (strings->count > INT_MAX) elog(ERROR, "an array of %zu elements", strings->count);
  *elements = palloc(sizeof(Datum) * strings->count);
  *nulls = palloc0(sizeof(bool) * strings->count);
  *count = (int)strings->count;
  for (size_t i = 0; i < strings->count; ++i) (*elements)[i] = text_of(strings->data[i]);
}

void iterate_jsonb_values(Jsonb* jb, uint32 flags, void* state, JsonIterateStringValuesAction action) {
  (void)flags;
  const struct Strings* strings = (const struct Strings*)jb;
  for (size_t i = 0; i < strings->count; ++i) {
    check_text(strings->data[i].data, strings->data[i].size);
    action(state, (char*)(strings->data[i].data), (int)strings->data[i].size);
  }
}

// The array of real that tsrank.c reads the weights from, after it checked
// what ArrayGetNItems and array_contains_nulls say of it.
static Datum weights_of(const struct pg_ts_weights* w) {
  Size data = MAXALIGN(sizeof(ArrayType) + 2 * MAXDIM * sizeof(int));
  ArrayType* array = palloc0(data + (Size)w->count * sizeof(float4));
  SET_VARSIZE(array, data + (Size)w->count * sizeof(float4));
  array->ndim = w->dimensions;
  array->dataoffset = w->nulls ? (int32)data : 0;
  if (w->dimensions == 1) *ARR_DIMS(array) = w->count;
  if (w->count > 0) memcpy(ARR_DATA_PTR(array), w->data, (Size)w->count * sizeof(float4));
  return PointerGetDatum(array);
}

int ArrayGetNItems(int dimensions, const int* sizes) { return dimensions == 1 ? sizes[0] : 0; }
bool array_contains_nulls(ArrayType* array) { return ARR_HASNULL(array); }

struct Call {
  enum pg_ts_function function;
  const struct pg_ts_arguments* args;
};

static Datum first_of(const struct pg_ts_arguments* a) { return varlena_of(a->first.data, a->first.size); }
static Datum second_of(const struct pg_ts_arguments* a) { return varlena_of(a->second.data, a->second.size); }

static void give_value(Datum value) { give(value, PG_TS_VALUE, NULL, NULL); }

static Datum rank_of(PGFunction function, const struct pg_ts_arguments* a) {
  return DirectFunctionCall4(function, weights_of(&a->weights), first_of(a), second_of(a), Int32GetDatum(a->number));
}

static Datum headline_of(const struct pg_ts_arguments* a) {
  Datum options = a->options.data == NULL ? PointerGetDatum(NULL) : text_of(a->options);
  return DirectFunctionCall4(ts_headline_byid_opt, ObjectIdGetDatum((Oid)a->config), text_of(a->text), first_of(a), options);
}

static void call_one(const void* arg) {
  const struct pg_ts_arguments* a = ((const struct Call*)arg)->args;
  switch (((const struct Call*)arg)->function) {
    case PG_TS_STRIP: give_value(DirectFunctionCall1(tsvector_strip, first_of(a))); return;
    case PG_TS_LENGTH: call.result.number = DatumGetInt32(DirectFunctionCall1(tsvector_length, first_of(a))); return;
    case PG_TS_SETWEIGHT: give_value(DirectFunctionCall2(tsvector_setweight, first_of(a), CharGetDatum(a->weight))); return;
    case PG_TS_SETWEIGHT_OF:
      give_value(DirectFunctionCall3(tsvector_setweight_by_filter, first_of(a), CharGetDatum(a->weight), strings_of(a)));
      return;
    case PG_TS_CONCAT: give_value(DirectFunctionCall2(tsvector_concat, first_of(a), second_of(a))); return;
    case PG_TS_NUMNODE: call.result.number = DatumGetInt32(DirectFunctionCall1(tsquery_numnode, first_of(a))); return;
    case PG_TS_QUERYTREE: give_value(DirectFunctionCall1(tsquerytree, first_of(a))); return;
    case PG_TS_AND: give_query(DirectFunctionCall2(tsquery_and, first_of(a), second_of(a)), PG_TS_VALUE); return;
    case PG_TS_OR: give_query(DirectFunctionCall2(tsquery_or, first_of(a), second_of(a)), PG_TS_VALUE); return;
    case PG_TS_NOT: give_query(DirectFunctionCall1(tsquery_not, first_of(a)), PG_TS_VALUE); return;
    case PG_TS_PHRASE:
      give_query(DirectFunctionCall3(tsquery_phrase_distance, first_of(a), second_of(a), Int32GetDatum(a->number)), PG_TS_VALUE);
      return;
    case PG_TS_RANK: call.result.rank = DatumGetFloat4(rank_of(ts_rank_wttf, a)); return;
    case PG_TS_RANK_CD: call.result.rank = DatumGetFloat4(rank_of(ts_rankcd_wttf, a)); return;
    case PG_TS_HEADLINE: give_value(headline_of(a)); return;
    case PG_TS_STRINGS_TO_TSVECTOR:
      give_value(DirectFunctionCall2(jsonb_string_to_tsvector_byid, ObjectIdGetDatum((Oid)a->config), strings_of(a)));
      return;
  }
  elog(ERROR, "unknown text search function: %d", (int)((const struct Call*)arg)->function);
}

struct pg_ts_result pg_ts_call(struct pg_ts_limits limits, enum pg_ts_function function, const struct pg_ts_arguments* args) {
  const struct Call c = {.function = function, .args = args};
  return run(limits, call_one, &c);
}

struct pg_ts_result pg_ts_vector(struct pg_ts_limits limits, enum pg_ts_vector_source from, int config, const char* data,
                                 size_t size, enum pg_ts_form as) {
  const struct Source s = {.from = (int)from, .config = config, .data = data, .size = size, .as = as};
  return run(limits, make_vector, &s);
}

struct pg_ts_result pg_ts_query(struct pg_ts_limits limits, enum pg_ts_query_source from, int config, const char* data,
                                size_t size, enum pg_ts_form as) {
  const struct Source s = {.from = (int)from, .config = config, .data = data, .size = size, .as = as};
  return run(limits, make_query, &s);
}

struct pg_ts_result pg_ts_match(struct pg_ts_limits limits, const char* vector, size_t vector_size, const char* query,
                                size_t query_size) {
  const struct Match m = {.vector = vector, .vector_size = vector_size, .query = query, .query_size = query_size};
  return run(limits, match, &m);
}

// ------------------------------------- the parser, dictionaries, configurations

// Each language's stemmer, from snowball/libstemmer.
#define STEMMER(name, ascii)                          \
  extern struct SN_env* name##_UTF_8_create_env(void); \
  extern int name##_UTF_8_stem(struct SN_env*);
LANGUAGES(STEMMER)

// snowball/stopwords/*.stop: stop_words_<language>, in byte order, then a
// null; the null alone for a language without a list.
#include "stop_words.inc"

struct Language {
  int number;
  struct SN_env* (*create)(void);
  int (*stem)(struct SN_env*);
  const char* const* stop_words;
  size_t stop_word_count;
};

#define LANGUAGE(name, ascii) \
  {k_##name, name##_UTF_8_create_env, name##_UTF_8_stem, stop_words_##name, lengthof(stop_words_##name) - 1},
static const struct Language kLanguage[kLanguages] = {LANGUAGES(LANGUAGE)};

static int compare_words(const void* a, const void* b) { return strcmp(a, *(const char* const*)b); }

static bool is_stop_word(const struct Language* language, const char* word) {
  return bsearch(word, language->stop_words, language->stop_word_count, sizeof language->stop_words[0], compare_words) != NULL;
}

// The dictionary `simple`: the word in lower case.
static Datum simple_lexize(PG_FUNCTION_ARGS) {
  TSLexeme* out = palloc0(sizeof(TSLexeme) * 2);
  out->lexeme = lowerstr_with_len((char*)PG_GETARG_POINTER(1), PG_GETARG_INT32(2));
  PG_RETURN_POINTER(out);
}

// A dictionary `<language>_stem` (snowball/dict_snowball.c): no lexeme for a
// stop word, a word over 1,000 bytes as it is, else its stem.
static Datum snowball_lexize(PG_FUNCTION_ARGS) {
  const struct Language* language = (const struct Language*)PG_GETARG_POINTER(0);
  int32 size = PG_GETARG_INT32(2);
  char* word = lowerstr_with_len((char*)PG_GETARG_POINTER(1), size);
  TSLexeme* out = palloc0(sizeof(TSLexeme) * 2);
  if (size > 1000) {
    out->lexeme = word;
  } else if (*word != '\0' && !is_stop_word(language, word)) {
    struct SN_env** stemmer = &call.stemmers[language->number];
    if (*stemmer == NULL) *stemmer = language->create();
    struct SN_env* z = *stemmer;
    SN_set_current(z, (int)strlen(word), (const symbol*)word);
    language->stem(z);
    if (z->p != NULL && z->l != 0) {
      word = repalloc(word, (Size)z->l + 1);
      memcpy(word, z->p, (size_t)z->l);
      word[z->l] = '\0';
    }
    out->lexeme = word;
  }
  PG_RETURN_POINTER(out);
}

TSParserCacheEntry* lookup_ts_parser_cache(Oid id) {
  static const TSParserCacheEntry parser = {.isvalid = true,
                                            .headlineOid = 1,  // read for being there
                                            .prsstart = {.fn_addr = prsd_start},
                                            .prstoken = {.fn_addr = prsd_nexttoken},
                                            .prsend = {.fn_addr = prsd_end},
                                            .prsheadline = {.fn_addr = prsd_headline}};
  (void)id;
  return (TSParserCacheEntry*)(&parser);
}

// Dictionaries and configurations have the same numbers: `simple`'s, then a
// language's after it.
#define NUMBER_OF(language) (PG_TS_SIMPLE + 1 + k_##language)

#define DICTIONARY(name, ascii)       \
  {.dictId = NUMBER_OF(name),         \
   .isvalid = true,                   \
   .lexize = {.fn_addr = snowball_lexize}, \
   .dictData = (void*)&kLanguage[k_##name]},
static const TSDictionaryCacheEntry kDictionaries[] = {
    {.dictId = PG_TS_SIMPLE, .isvalid = true, .lexize = {.fn_addr = simple_lexize}}, LANGUAGES(DICTIONARY)};

TSDictionaryCacheEntry* lookup_ts_dictionary_cache(Oid id) {
  return (TSDictionaryCacheEntry*)(&kDictionaries[id - PG_TS_SIMPLE]);
}

// pg_ts_config_map of a configuration: the dictionary of each token type of
// the parser, `ascii` for words of ASCII letters alone, `word` for others.
// Blanks, tags, protocols and entities have none.
#define ONE(number) {1, (Oid[]){number}}
#define TOKEN_MAP(ascii, word)                                                                              \
  ((ListDictionary[]){                                                                                      \
      [1] = ONE(ascii),         /* asciiword */                                                             \
      [2] = ONE(word),          /* word */                                                                  \
      [3] = ONE(PG_TS_SIMPLE),  /* numword */                                                               \
      [4] = ONE(PG_TS_SIMPLE),  /* email */                                                                 \
      [5] = ONE(PG_TS_SIMPLE),  /* url */                                                                   \
      [6] = ONE(PG_TS_SIMPLE),  /* host */                                                                  \
      [7] = ONE(PG_TS_SIMPLE),  /* sfloat */                                                                \
      [8] = ONE(PG_TS_SIMPLE),  /* version */                                                               \
      [9] = ONE(PG_TS_SIMPLE),  /* hword_numpart */                                                         \
      [10] = ONE(word),         /* hword_part */                                                            \
      [11] = ONE(ascii),        /* hword_asciipart */                                                       \
      [15] = ONE(PG_TS_SIMPLE), /* numhword */                                                              \
      [16] = ONE(ascii),        /* asciihword */                                                            \
      [17] = ONE(word),         /* hword */                                                                 \
      [18] = ONE(PG_TS_SIMPLE), /* url_path */                                                              \
      [19] = ONE(PG_TS_SIMPLE), /* file */                                                                  \
      [20] = ONE(PG_TS_SIMPLE), /* float */                                                                 \
      [21] = ONE(PG_TS_SIMPLE), /* int */                                                                   \
      [22] = ONE(PG_TS_SIMPLE), /* uint */                                                                  \
      [23] = {0, NULL}          /* entity */                                                                \
  })

#define CONFIGURATION(name, ascii) \
  {.cfgId = NUMBER_OF(name), .isvalid = true, .lenmap = 24, .map = TOKEN_MAP(NUMBER_OF(ascii), NUMBER_OF(name))},
static const TSConfigCacheEntry kConfigurations[] = {
    {.cfgId = PG_TS_SIMPLE, .isvalid = true, .lenmap = 24, .map = TOKEN_MAP(PG_TS_SIMPLE, PG_TS_SIMPLE)},
    LANGUAGES(CONFIGURATION)};

TSConfigCacheEntry* lookup_ts_config_cache(Oid id) {
  if (id < PG_TS_SIMPLE || id - PG_TS_SIMPLE >= lengthof(kConfigurations)) {
    elog(ERROR, "cache lookup failed for text search configuration %u", id);
  }
  return (TSConfigCacheEntry*)(&kConfigurations[id - PG_TS_SIMPLE]);
}

const char* pg_ts_config_name(int config) {
#define NAME(name, ascii) #name,
  static const char* const names[] = {"simple", LANGUAGES(NAME)};
  return config < PG_TS_SIMPLE || config > (int)lengthof(names) ? NULL : names[config - PG_TS_SIMPLE];
}

// default_text_search_config. Every call here names its configuration.
Oid getTSCurrentConfig(bool emit_error) {
  (void)emit_error;
  elog(ERROR, "a text search call without a configuration");
}

// ---------------------------------------------- characters: C.UTF-8's classes

// Where glibc's C.UTF-8 and PostgreSQL's Unicode tables differ, for the
// characters those tables know: 33 marks it calls letters, and 4 spaces
// (no-break ones and NEXT LINE) it does not call spaces. Its other rule is
// that a decimal digit outside ASCII is a letter.
static bool is_letter_mark(unsigned c) { return (c >= 0x0363 && c <= 0x036F) || (c >= 0x1DD3 && c <= 0x1DE6); }

int pg_ts_is_alpha(unsigned c) { return pg_u_isalpha(c) || (c > 0x7F && pg_u_isdigit(c, false)) || is_letter_mark(c); }
int pg_ts_is_digit(unsigned c) { return c >= '0' && c <= '9'; }
int pg_ts_is_alnum(unsigned c) { return pg_ts_is_alpha(c) || pg_ts_is_digit(c); }
int pg_ts_is_print(unsigned c) { return pg_u_isprint(c); }
int pg_ts_is_space(unsigned c) {
  return pg_u_isspace(c) && c != 0x0085 && c != 0x00A0 && c != 0x2007 && c != 0x202F;
}
int pg_ts_is_xdigit(unsigned c) { return pg_u_isxdigit(c, true); }
unsigned pg_ts_lower(unsigned c) { return unicode_lowercase_simple(c); }

struct mbinterval {
  unsigned int first;
  unsigned int last;
};

#include "common/unicode_nonspacing_table.h"

// common/wchar.c's display width of a character, of which text search asks
// only whether it is 0.
int pg_dsplen(const char* s) {
  unsigned c = utf8_to_unicode((const unsigned char*)s);
  if (c == 0) return 0;
  size_t lo = 0;
  size_t hi = lengthof(nonspacing);
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (nonspacing[mid].last < c) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo < lengthof(nonspacing) && nonspacing[lo].first <= c ? 0 : 1;
}

// False: the database's character type is C.UTF-8, not C.
bool database_ctype_is_c = false;

// ------------------------------------------------------------- the rest of mbutils.c

static int utf8_length(const char* s) { return pg_utf_mblen((const unsigned char*)s); }

// Fails unless the character at `s`, whose first byte says `length`, has
// `held` bytes at least.
static int whole_character(const char* s, int length, ptrdiff_t held) {
  if (length > held) report_invalid_encoding(PG_UTF8, s, (int)held);
  return length;
}

int pg_mblen_unbounded(const char* s) { return utf8_length(s); }

int pg_mblen_with_len(const char* s, int limit) { return whole_character(s, utf8_length(s), limit); }

int pg_mblen_range(const char* s, const char* end) { return whole_character(s, utf8_length(s), end - s); }

int pg_mblen_cstr(const char* s) {
  int length = utf8_length(s);
  return whole_character(s, length, length == 1 ? 1 : (ptrdiff_t)strnlen(s, (size_t)length));
}

// Both between UTF-8 and the wide characters above, whatever wchar_t's
// encoding in the host's locale. `size` counts wide characters, one of them
// the 0 that ends the string.
size_t char2wchar(wchar_t* to, size_t size, const char* from, size_t from_size, pg_locale_t locale) {
  (void)locale;
  const char* end = from + from_size;
  size_t n = 0;
  while (from < end && n + 1 < size) {
    int length = pg_mblen_range(from, end);
    to[n++] = (wchar_t)utf8_to_unicode((const unsigned char*)from);
    from += length;
  }
  if (size > 0) to[n] = 0;
  return n;
}

size_t wchar2char(char* to, const wchar_t* from, size_t size, pg_locale_t locale) {
  (void)locale;
  size_t n = 0;
  for (; *from != 0; ++from) {
    unsigned char utf8[4];
    unicode_to_utf8((pg_wchar)*from, utf8);
    size_t length = (size_t)pg_utf_mblen(utf8);
    if (n + length >= size) break;
    memcpy(to + n, utf8, length);
    n += length;
  }
  if (size > 0) to[n] = '\0';
  return n;
}

// Called only when the character type is C.
int pg_mb2wchar_with_len(const char* from, pg_wchar* to, int size) {
  (void)from;
  (void)to;
  (void)size;
  elog(ERROR, "text search never reads characters as C's");
}

// ---------------------------------------------------------- fmgr.c, varlena.c

static Datum call_function(PGFunction function, FmgrInfo* info, Oid collation, int count, const Datum* args) {
  LOCAL_FCINFO(fcinfo, 4);
  InitFunctionCallInfoData(*fcinfo, info, count, collation, NULL, NULL);
  for (int i = 0; i < count; ++i) {
    fcinfo->args[i].value = args[i];
    fcinfo->args[i].isnull = false;
  }
  return function(fcinfo);
}

Datum DirectFunctionCall1Coll(PGFunction function, Oid collation, Datum a) {
  return call_function(function, NULL, collation, 1, (Datum[]){a});
}
Datum DirectFunctionCall2Coll(PGFunction function, Oid collation, Datum a, Datum b) {
  return call_function(function, NULL, collation, 2, (Datum[]){a, b});
}
Datum DirectFunctionCall3Coll(PGFunction function, Oid collation, Datum a, Datum b, Datum c) {
  return call_function(function, NULL, collation, 3, (Datum[]){a, b, c});
}
Datum DirectFunctionCall4Coll(PGFunction function, Oid collation, Datum a, Datum b, Datum c, Datum d) {
  return call_function(function, NULL, collation, 4, (Datum[]){a, b, c, d});
}
Datum FunctionCall1Coll(FmgrInfo* info, Oid collation, Datum a) {
  return call_function(info->fn_addr, info, collation, 1, (Datum[]){a});
}
Datum FunctionCall2Coll(FmgrInfo* info, Oid collation, Datum a, Datum b) {
  return call_function(info->fn_addr, info, collation, 2, (Datum[]){a, b});
}
Datum FunctionCall3Coll(FmgrInfo* info, Oid collation, Datum a, Datum b, Datum c) {
  return call_function(info->fn_addr, info, collation, 3, (Datum[]){a, b, c});
}
Datum FunctionCall4Coll(FmgrInfo* info, Oid collation, Datum a, Datum b, Datum c, Datum d) {
  return call_function(info->fn_addr, info, collation, 4, (Datum[]){a, b, c, d});
}

// No value here is compressed or stored out of line.
struct varlena* pg_detoast_datum(struct varlena* value) { return value; }
struct varlena* pg_detoast_datum_packed(struct varlena* value) { return value; }
struct varlena* pg_detoast_datum_copy(struct varlena* value) {
  Size size = VARSIZE_ANY(value);
  return memcpy(palloc(size), value, size);
}

text* cstring_to_text_with_len(const char* s, int size) {
  text* out = palloc((Size)size + VARHDRSZ);
  SET_VARSIZE(out, size + VARHDRSZ);
  if (size > 0) memcpy(VARDATA(out), s, (size_t)size);
  return out;
}

text* cstring_to_text(const char* s) { return cstring_to_text_with_len(s, (int)strlen(s)); }

char* text_to_cstring(const text* t) {
  Size size = VARSIZE_ANY_EXHDR(t);
  char* out = palloc(size + 1);
  memcpy(out, VARDATA_ANY(t), size);
  out[size] = '\0';
  return out;
}

// ------------------------------------------- define.c, numutils.c, string.c

// The text of an option deserialize_deflist read, which makes no node but
// these four.
char* defGetString(DefElem* option) {
  switch (nodeTag(option->arg)) {
    case T_Integer: return psprintf("%ld", (long)intVal(option->arg));
    case T_Float: return castNode(Float, option->arg)->fval;
    case T_Boolean: return boolVal(option->arg) ? "true" : "false";
    case T_String: return strVal(option->arg);
    default: elog(ERROR, "unrecognized node type: %d", (int)nodeTag(option->arg));
  }
}

int32 pg_strtoint32(const char* s) { return pg_strtoint32_safe(s, NULL); }

int strtoint(const char* restrict s, char** restrict end, int base) {
  long value = strtol(s, end, base);
  if (value != (int)value) errno = ERANGE;
  return (int)value;
}

// ----------------------------------------------------- pqformat.c: binary forms

void pq_begintypsend(StringInfo out) {
  initStringInfo(out);
  appendStringInfoSpaces(out, VARHDRSZ);  // the length pq_endtypsend writes
}

bytea* pq_endtypsend(StringInfo out) {
  SET_VARSIZE(out->data, out->len);
  return (bytea*)out->data;
}

void pq_sendtext(StringInfo out, const char* s, int size) { appendBinaryStringInfo(out, s, size); }

void pq_sendstring(StringInfo out, const char* s) { appendBinaryStringInfo(out, s, (int)strlen(s) + 1); }

unsigned int pq_getmsgint(StringInfo in, int size) {
  if (in->len - in->cursor < size) {
    ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION), errmsg("insufficient data left in message")));
  }
  unsigned int v = 0;
  for (int i = 0; i < size; ++i) v = v << 8 | (unsigned char)in->data[in->cursor++];
  return v;
}

const char* pq_getmsgstring(StringInfo in) {
  const char* s = in->data + in->cursor;
  size_t size = strlen(s);
  if (in->cursor + (ptrdiff_t)size >= in->len) {
    ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION), errmsg("invalid string in message")));
  }
  in->cursor += (int)size + 1;
  pg_verify_mbstr(PG_UTF8, s, (int)size, false);
  return s;
}

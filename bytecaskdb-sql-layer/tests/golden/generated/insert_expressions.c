// INSERT INTO doc (id, title, n) VALUES ($1, lower($2) || '!', length($2) + 1)
// schema: catalog v4
// objects: TBL_4 doc, COL_4_0 doc.id, COL_4_1 doc.title, COL_4_2 doc.body, COL_4_3 doc.n, COL_4_4 doc.twice, COL_4_5 doc.words
#include "bc_plan.h"
enum { TBL_4 = 4, COL_4_0 = 0, COL_4_1 = 1, COL_4_2 = 2, COL_4_3 = 3, COL_4_4 = 4, COL_4_5 = 5 };

void plan(bc_ctx *cx) {
  bc_row r = bc_row_begin(cx, TBL_4);
  bc_row_set_param(cx, r, COL_4_0, 0);
  bc_view v0 = bc_empty(cx);
  bool n0 = bc_param_null(cx, 1);
  if (!n0) {
    v0 = bc_text_case(cx, bc_param_bytes(cx, 1), false);
  }
  bc_view v1 = bc_empty(cx);
  bool n1 = n0 || bc_param_null(cx, 2);
  if (!n1) {
    v1 = bc_concat(cx, v0, bc_param_bytes(cx, 2));
  }
  if (n1) {
    bc_row_set_null(cx, r, COL_4_1);
  } else {
    bc_row_set_bytes(cx, r, COL_4_1, v1);
  }
  int64_t v2 = 0;
  bool n2 = bc_param_null(cx, 1);
  if (!n2) {
    v2 = bc_char_length(cx, bc_param_bytes(cx, 1));
  }
  int64_t v3 = 0;
  bool n3 = n2 || bc_param_null(cx, 3);
  if (!n3) {
    v3 = bc_check_int(cx, bc_add(cx, v2, bc_param_i64(cx, 3)), BC_INTEGER, TBL_4);
  }
  if (n3) {
    bc_row_set_null(cx, r, COL_4_3);
  } else {
    bc_row_set_i64(cx, r, COL_4_3, v3);
  }
  bc_view pr = bc_row_peek(cx, r);
  int64_t v4 = 0;
  bool n4 = bc_col_null(cx, pr, COL_4_3) || bc_param_null(cx, 4);
  if (!n4) {
    v4 = bc_check_int(cx, bc_mul(cx, bc_col_i64(cx, pr, COL_4_3), bc_param_i64(cx, 4)), BC_INTEGER, TBL_4);
  }
  if (n4) {
    bc_row_set_null(cx, r, COL_4_4);
  } else {
    bc_row_set_i64(cx, r, COL_4_4, v4);
  }
  bc_view v5; v5.i = 0; v5.g = 0;
  bool n5 = 1;
  if (n5) {
    n5 = bc_col_null(cx, pr, COL_4_1);
    if (!n5) {
      v5 = bc_col_bytes(cx, pr, COL_4_1);
    }
  }
  if (n5) {
    n5 = bc_param_null(cx, 5);
    if (!n5) {
      v5 = bc_param_bytes(cx, 5);
    }
  }
  bc_view v6 = bc_empty(cx);
  bool n6 = n5 || bc_param_null(cx, 6);
  if (!n6) {
    v6 = bc_concat(cx, v5, bc_param_bytes(cx, 6));
  }
  bc_view v7; v7.i = 0; v7.g = 0;
  bool n7 = 1;
  if (n7) {
    n7 = bc_col_null(cx, pr, COL_4_2);
    if (!n7) {
      v7 = bc_col_bytes(cx, pr, COL_4_2);
    }
  }
  if (n7) {
    n7 = bc_param_null(cx, 7);
    if (!n7) {
      v7 = bc_param_bytes(cx, 7);
    }
  }
  bc_view v8 = bc_empty(cx);
  bool n8 = n6 || n7;
  if (!n8) {
    v8 = bc_concat(cx, v6, v7);
  }
  bc_tsv v9; v9.i = 0; v9.g = 0;
  bool n9 = n8;
  if (!n9) {
    v9 = bc_tsv_of(cx, 8, v8);
  }
  if (n9) {
    bc_row_set_null(cx, r, COL_4_5);
  } else {
    bc_row_set_tsv(cx, r, COL_4_5, v9);
  }
  bc_insert(cx, TBL_4, bc_row_end(cx, r), 0);
  bc_emit_count(cx, 1);
}

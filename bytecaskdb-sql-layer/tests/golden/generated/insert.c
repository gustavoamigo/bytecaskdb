// INSERT INTO doc (id, title, body, n) VALUES ($1, $2, $3, $4) RETURNING twice, words
// schema: catalog v4
// objects: TBL_4 doc, COL_4_0 doc.id, COL_4_1 doc.title, COL_4_2 doc.body, COL_4_3 doc.n, COL_4_4 doc.twice, COL_4_5 doc.words
#include "bc_plan.h"
enum { TBL_4 = 4, COL_4_0 = 0, COL_4_1 = 1, COL_4_2 = 2, COL_4_3 = 3, COL_4_4 = 4, COL_4_5 = 5 };

void plan(bc_ctx *cx) {
  bc_row r = bc_row_begin(cx, TBL_4);
  bc_row_set_param(cx, r, COL_4_0, 0);
  bc_row_set_param(cx, r, COL_4_1, 1);
  bc_row_set_param(cx, r, COL_4_2, 2);
  bc_row_set_param(cx, r, COL_4_3, 3);
  bc_view pr = bc_row_peek(cx, r);
  int64_t v0 = 0;
  bool n0 = bc_col_null(cx, pr, COL_4_3) || bc_param_null(cx, 4);
  if (!n0) {
    v0 = bc_check_int(cx, bc_mul(cx, bc_col_i64(cx, pr, COL_4_3), bc_param_i64(cx, 4)), BC_INTEGER, TBL_4);
  }
  if (n0) {
    bc_row_set_null(cx, r, COL_4_4);
  } else {
    bc_row_set_i64(cx, r, COL_4_4, v0);
  }
  bc_view v1; v1.i = 0; v1.g = 0;
  bool n1 = 1;
  if (n1) {
    n1 = bc_col_null(cx, pr, COL_4_1);
    if (!n1) {
      v1 = bc_col_bytes(cx, pr, COL_4_1);
    }
  }
  if (n1) {
    n1 = bc_param_null(cx, 5);
    if (!n1) {
      v1 = bc_param_bytes(cx, 5);
    }
  }
  bc_view v2 = bc_empty(cx);
  bool n2 = n1 || bc_param_null(cx, 6);
  if (!n2) {
    v2 = bc_concat(cx, v1, bc_param_bytes(cx, 6));
  }
  bc_view v3; v3.i = 0; v3.g = 0;
  bool n3 = 1;
  if (n3) {
    n3 = bc_col_null(cx, pr, COL_4_2);
    if (!n3) {
      v3 = bc_col_bytes(cx, pr, COL_4_2);
    }
  }
  if (n3) {
    n3 = bc_param_null(cx, 7);
    if (!n3) {
      v3 = bc_param_bytes(cx, 7);
    }
  }
  bc_view v4 = bc_empty(cx);
  bool n4 = n2 || n3;
  if (!n4) {
    v4 = bc_concat(cx, v2, v3);
  }
  bc_tsv v5; v5.i = 0; v5.g = 0;
  bool n5 = n4;
  if (!n5) {
    v5 = bc_tsv_of(cx, 8, v4);
  }
  if (n5) {
    bc_row_set_null(cx, r, COL_4_5);
  } else {
    bc_row_set_tsv(cx, r, COL_4_5, v5);
  }
  bc_view nr = bc_row_end(cx, r);
  bc_insert(cx, TBL_4, nr, 0);
  bc_emit_begin(cx);
  bc_emit_i64(cx, bc_col_i64(cx, nr, COL_4_4));
  if (bc_col_null(cx, nr, COL_4_5)) {
    bc_emit_null(cx);
  } else {
    bc_emit_tsv(cx, bc_col_tsv(cx, nr, COL_4_5));
  }
  bc_emit_end(cx);
  bc_emit_count(cx, 1);
}

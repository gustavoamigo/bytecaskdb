// UPDATE doc SET body = $2 WHERE id = $1
// schema: catalog v4
// objects: TBL_4 doc, COL_4_1 doc.title, COL_4_2 doc.body, COL_4_5 doc.words
#include "bc_plan.h"
enum { TBL_4 = 4, COL_4_1 = 1, COL_4_2 = 2, COL_4_5 = 5 };

void plan(bc_ctx *cx) {
  if (bc_param_null(cx, 0)) {
    bc_emit_count(cx, 0);
    return;
  }
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, TBL_4, 0, 1), &found);
  if (!found) {
    bc_emit_count(cx, 0);
    return;
  }
  bc_row r = bc_row_from(cx, TBL_4, old);
  bc_row_set_param(cx, r, COL_4_2, 1);
  bc_row_set_null(cx, r, COL_4_5);
  bc_view pr = bc_row_peek(cx, r);
  bc_view v0; v0.i = 0; v0.g = 0;
  bool n0 = 1;
  if (n0) {
    n0 = bc_col_null(cx, pr, COL_4_1);
    if (!n0) {
      v0 = bc_col_bytes(cx, pr, COL_4_1);
    }
  }
  if (n0) {
    n0 = bc_param_null(cx, 2);
    if (!n0) {
      v0 = bc_param_bytes(cx, 2);
    }
  }
  bc_view v1 = bc_empty(cx);
  bool n1 = n0 || bc_param_null(cx, 3);
  if (!n1) {
    v1 = bc_concat(cx, v0, bc_param_bytes(cx, 3));
  }
  bc_view v2; v2.i = 0; v2.g = 0;
  bool n2 = 1;
  if (n2) {
    n2 = bc_col_null(cx, pr, COL_4_2);
    if (!n2) {
      v2 = bc_col_bytes(cx, pr, COL_4_2);
    }
  }
  if (n2) {
    n2 = bc_param_null(cx, 4);
    if (!n2) {
      v2 = bc_param_bytes(cx, 4);
    }
  }
  bc_view v3 = bc_empty(cx);
  bool n3 = n1 || n2;
  if (!n3) {
    v3 = bc_concat(cx, v1, v2);
  }
  bc_tsv v4; v4.i = 0; v4.g = 0;
  bool n4 = n3;
  if (!n4) {
    v4 = bc_tsv_of(cx, 8, v3);
  }
  if (n4) {
    bc_row_set_null(cx, r, COL_4_5);
  } else {
    bc_row_set_tsv(cx, r, COL_4_5, v4);
  }
  bc_update(cx, TBL_4, old, bc_row_end(cx, r), 0, 0);
  bc_emit_count(cx, 1);
}

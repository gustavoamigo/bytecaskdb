// INSERT INTO doc (id, title, n) SELECT id + 1000, body, n FROM doc WHERE id < $1
// schema: catalog v4
// objects: TBL_4 doc, COL_4_0 doc.id, COL_4_1 doc.title, COL_4_2 doc.body, COL_4_3 doc.n, COL_4_4 doc.twice, COL_4_5 doc.words
#include "bc_plan.h"
enum { TBL_4 = 4, COL_4_0 = 0, COL_4_1 = 1, COL_4_2 = 2, COL_4_3 = 3, COL_4_4 = 4, COL_4_5 = 5 };

void plan(bc_ctx *cx) {
  if (bc_param_null(cx, 0)) {
    bc_emit_count(cx, 0);
    return;
  }
  int64_t inserted = 0;
  bc_view lo = bc_empty(cx);
  bc_view hi = bc_key_params(cx, TBL_4, 0, 1);
  bc_cursor c = bc_scan_open(cx, TBL_4, lo, hi, BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) {
    bc_view row = bc_scan_row(cx, c);
    int64_t v0 = 0;
    bool n0 = bc_param_null(cx, 1);
    if (!n0) {
      v0 = bc_add_bigint(cx, bc_col_i64(cx, row, COL_4_0), bc_param_i64(cx, 1), 0);
    }
    {
      bc_row r = bc_row_begin(cx, TBL_4);
      if (n0) {
        bc_row_set_null(cx, r, COL_4_0);
      } else {
        bc_row_set_i64(cx, r, COL_4_0, v0);
      }
      if (bc_col_null(cx, row, COL_4_2)) {
        bc_row_set_null(cx, r, COL_4_1);
      } else {
        bc_row_set_bytes(cx, r, COL_4_1, bc_col_bytes(cx, row, COL_4_2));
      }
      if (bc_col_null(cx, row, COL_4_3)) {
        bc_row_set_null(cx, r, COL_4_3);
      } else {
        bc_row_set_i64(cx, r, COL_4_3, bc_col_i64(cx, row, COL_4_3));
      }
      bc_view pr = bc_row_peek(cx, r);
      int64_t v1 = 0;
      bool n1 = bc_col_null(cx, pr, COL_4_3) || bc_param_null(cx, 2);
      if (!n1) {
        v1 = bc_check_int(cx, bc_mul(cx, bc_col_i64(cx, pr, COL_4_3), bc_param_i64(cx, 2)), BC_INTEGER, TBL_4);
      }
      if (n1) {
        bc_row_set_null(cx, r, COL_4_4);
      } else {
        bc_row_set_i64(cx, r, COL_4_4, v1);
      }
      bc_view v2; v2.i = 0; v2.g = 0;
      bool n2 = 1;
      if (n2) {
        n2 = bc_col_null(cx, pr, COL_4_1);
        if (!n2) {
          v2 = bc_col_bytes(cx, pr, COL_4_1);
        }
      }
      if (n2) {
        n2 = bc_param_null(cx, 3);
        if (!n2) {
          v2 = bc_param_bytes(cx, 3);
        }
      }
      bc_view v3 = bc_empty(cx);
      bool n3 = n2 || bc_param_null(cx, 4);
      if (!n3) {
        v3 = bc_concat(cx, v2, bc_param_bytes(cx, 4));
      }
      bc_view v4; v4.i = 0; v4.g = 0;
      bool n4 = 1;
      if (n4) {
        n4 = bc_col_null(cx, pr, COL_4_2);
        if (!n4) {
          v4 = bc_col_bytes(cx, pr, COL_4_2);
        }
      }
      if (n4) {
        n4 = bc_param_null(cx, 5);
        if (!n4) {
          v4 = bc_param_bytes(cx, 5);
        }
      }
      bc_view v5 = bc_empty(cx);
      bool n5 = n3 || n4;
      if (!n5) {
        v5 = bc_concat(cx, v3, v4);
      }
      bc_tsv v6; v6.i = 0; v6.g = 0;
      bool n6 = n5;
      if (!n6) {
        v6 = bc_tsv_of(cx, 8, v5);
      }
      if (n6) {
        bc_row_set_null(cx, r, COL_4_5);
      } else {
        bc_row_set_tsv(cx, r, COL_4_5, v6);
      }
      bc_insert(cx, TBL_4, bc_row_end(cx, r), 0);
      ++inserted;
    }
  }
  bc_emit_count(cx, inserted);
}

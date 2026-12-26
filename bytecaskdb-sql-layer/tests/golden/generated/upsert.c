// INSERT INTO doc (id, title, body, n) VALUES ($1, $2, $3, $4) ON CONFLICT (id) DO UPDATE SET title = EXCLUDED.title, body = doc.body, n = EXCLUDED.twice, twice = DEFAULT
// schema: catalog v4
// objects: TBL_4 doc, COL_4_0 doc.id, COL_4_1 doc.title, COL_4_2 doc.body, COL_4_3 doc.n, COL_4_4 doc.twice, COL_4_5 doc.words
#include "bc_plan.h"
enum { TBL_4 = 4, COL_4_0 = 0, COL_4_1 = 1, COL_4_2 = 2, COL_4_3 = 3, COL_4_4 = 4, COL_4_5 = 5 };

void plan(bc_ctx *cx) {
  int64_t inserted = 0;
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
  bc_view old = bc_empty(cx);
  if (bc_insert_or_existing(cx, TBL_4, nr, TBL_4, 0, &old)) {
  } else {
    bc_row r = bc_row_from(cx, TBL_4, old);
    bc_row_set_param(cx, r, COL_4_1, 1);
    if (bc_col_null(cx, old, COL_4_2)) {
      bc_row_set_null(cx, r, COL_4_2);
    } else {
      bc_row_set_bytes(cx, r, COL_4_2, bc_col_bytes(cx, old, COL_4_2));
    }
    bc_row_set_i64(cx, r, COL_4_3, bc_col_i64(cx, nr, COL_4_4));
    bc_row_set_null(cx, r, COL_4_4);
    bc_row_set_null(cx, r, COL_4_5);
    bc_view pr = bc_row_peek(cx, r);
    int64_t v6 = 0;
    bool n6 = bc_col_null(cx, pr, COL_4_3) || bc_param_null(cx, 8);
    if (!n6) {
      v6 = bc_check_int(cx, bc_mul(cx, bc_col_i64(cx, pr, COL_4_3), bc_param_i64(cx, 8)), BC_INTEGER, TBL_4);
    }
    if (n6) {
      bc_row_set_null(cx, r, COL_4_4);
    } else {
      bc_row_set_i64(cx, r, COL_4_4, v6);
    }
    bc_view v7; v7.i = 0; v7.g = 0;
    bool n7 = 1;
    if (n7) {
      n7 = bc_col_null(cx, pr, COL_4_1);
      if (!n7) {
        v7 = bc_col_bytes(cx, pr, COL_4_1);
      }
    }
    if (n7) {
      n7 = bc_param_null(cx, 9);
      if (!n7) {
        v7 = bc_param_bytes(cx, 9);
      }
    }
    bc_view v8 = bc_empty(cx);
    bool n8 = n7 || bc_param_null(cx, 10);
    if (!n8) {
      v8 = bc_concat(cx, v7, bc_param_bytes(cx, 10));
    }
    bc_view v9; v9.i = 0; v9.g = 0;
    bool n9 = 1;
    if (n9) {
      n9 = bc_col_null(cx, pr, COL_4_2);
      if (!n9) {
        v9 = bc_col_bytes(cx, pr, COL_4_2);
      }
    }
    if (n9) {
      n9 = bc_param_null(cx, 11);
      if (!n9) {
        v9 = bc_param_bytes(cx, 11);
      }
    }
    bc_view v10 = bc_empty(cx);
    bool n10 = n8 || n9;
    if (!n10) {
      v10 = bc_concat(cx, v8, v9);
    }
    bc_tsv v11; v11.i = 0; v11.g = 0;
    bool n11 = n10;
    if (!n11) {
      v11 = bc_tsv_of(cx, 8, v10);
    }
    if (n11) {
      bc_row_set_null(cx, r, COL_4_5);
    } else {
      bc_row_set_tsv(cx, r, COL_4_5, v11);
    }
    bc_update(cx, TBL_4, old, bc_row_end(cx, r), 0, 0);
  }
  ++inserted;
  bc_emit_count(cx, inserted);
}

// UPDATE p SET w = w - $3 WHERE a = $1 AND b = $2
// schema: catalog v7
// objects: TBL_4 p, COL_4_3 p.w
#include "bc_plan.h"
enum { TBL_4 = 4, COL_4_3 = 3 };

void plan(bc_ctx *cx) {
  if (bc_param_null(cx, 0) || bc_param_null(cx, 1)) {
    bc_emit_count(cx, 0);
    return;
  }
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, TBL_4, 0, 2), &found);
  if (!found) {
    bc_emit_count(cx, 0);
    return;
  }
  bc_row r = bc_row_from(cx, TBL_4, old);
  int64_t v0 = 0;
  bool n0 = bc_param_null(cx, 2);
  if (!n0) {
    v0 = bc_sub_bigint(cx, bc_col_i64(cx, old, COL_4_3), bc_param_i64(cx, 2), TBL_4);
  }
  if (n0) {
    bc_row_set_null(cx, r, COL_4_3);
  } else {
    bc_row_set_i64(cx, r, COL_4_3, v0);
  }
  bc_update(cx, TBL_4, old, bc_row_end(cx, r), 0, 0);
  bc_emit_count(cx, 1);
}

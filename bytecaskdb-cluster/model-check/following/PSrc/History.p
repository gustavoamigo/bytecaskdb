// SPDX-License-Identifier: MIT
// Histories, vacuum and recovery, as the engine documents them (CONTRACT.md).
//
// A unit is a standalone entry, a batch or a change marker. Each gets a unique
// id when it is written. A history is a sequence of ids: the unit at index i
// has sequence i + 1. A GAP is a sequence that no entry has, as a failed write
// leaves one. Only a promotion's marker may have none before it.
//
// A node keeps the full history as a ghost, and `gone`, the operations its
// vacuum dropped from it. What it can read or ship is the history less `gone`.

enum tKind { MARK, PUT1, BOTH, DEL0, GAP }  // BOTH: one plan that puts key 0 and key 1

type tMark = (at: int, id: int);  // a change marker and its own sequence

type tKv = (k0: int, k1: int);  // per key, the id of the unit whose put is live, 0 if absent

// The operation of the unit at sequence `s` on key `k`.
fun Op(s: int, k: int): int { return 2 * s + k; }

fun Puts(kind: tKind, k: int): bool {
  return kind == BOTH || (kind == PUT1 && k == 1);
}

fun Writes(kind: tKind, k: int): bool {
  return Puts(kind, k) || (kind == DEL0 && k == 0);
}

fun IsWrite(kind: tKind): bool { return kind != MARK && kind != GAP; }

// The visible contents after the first `upto` units, with `gone` missing.
fun Replay(kinds: seq[tKind], h: seq[int], gone: set[int], upto: int): tKv {
  var kv: tKv;
  var s: int;
  s = 1;
  while (s <= upto) {
    kv = Apply(kinds, kv, h[s - 1], s, gone);
    s = s + 1;
  }
  return kv;
}

fun Apply(kinds: seq[tKind], kv: tKv, id: int, s: int, gone: set[int]): tKv {
  if (Writes(kinds[id], 0) && !(Op(s, 0) in gone)) {
    if (Puts(kinds[id], 0)) { kv.k0 = id; } else { kv.k0 = 0; }
  }
  if (Writes(kinds[id], 1) && !(Op(s, 1) in gone)) { kv.k1 = id; }
  return kv;
}

// The marker at a sequence: the last one at or below it, 0 for none.
fun MarkerAt(kinds: seq[tKind], h: seq[int], s: int): int {
  while (s > 0) {
    if (kinds[h[s - 1]] == MARK) { return h[s - 1]; }
    s = s - 1;
  }
  return 0;
}

fun IsPrefix(a: seq[int], b: seq[int]): bool {
  var i: int;
  if (sizeof(a) > sizeof(b)) { return false; }
  while (i < sizeof(a)) {
    if (a[i] != b[i]) { return false; }
    i = i + 1;
  }
  return true;
}

fun Holds(h: seq[int], id: int): bool {
  var x: int;
  foreach (x in h) { if (x == id) { return true; } }
  return false;
}

fun Cut(h: seq[int], upto: int): seq[int] {
  var out: seq[int];
  var i: int;
  while (i < upto) {
    out += (i, h[i]);
    i = i + 1;
  }
  return out;
}

// Whether nothing is left of the unit at `s`, so changes_since skips it without
// an error. Change markers are always kept, and a compaction keeps batch markers.
fun Vanished(kinds: seq[tKind], h: seq[int], gone: set[int], s: int): bool {
  if (kinds[h[s - 1]] == GAP) { return true; }
  if (kinds[h[s - 1]] == DEL0) { return Op(s, 0) in gone; }
  if (kinds[h[s - 1]] == PUT1) { return Op(s, 1) in gone; }
  return false;
}

// All that a vacuum may drop at or below `retain`: dead puts, and tombstones
// that hide no older put any more, judged at the last open, whose highest
// sequence is `horizon`. The tombstone at `horizon` is kept (#949).
fun Vacuumed(kinds: seq[tKind], h: seq[int], gone: set[int], retain: int,
             horizon: int, dropHighest: bool): set[int] {
  var s: int;
  var newest: map[int, int];
  var hidden: bool;
  var older: int;
  s = 1;
  while (s <= sizeof(h)) {
    if (Writes(kinds[h[s - 1]], 0)) { newest[0] = s; }
    if (Writes(kinds[h[s - 1]], 1)) { newest[1] = s; }
    s = s + 1;
  }
  s = 1;
  while (s <= sizeof(h) && s <= retain) {
    if (Puts(kinds[h[s - 1]], 0) && newest[0] > s) { gone += (Op(s, 0)); }
    if (Puts(kinds[h[s - 1]], 1) && newest[1] > s) { gone += (Op(s, 1)); }
    if (kinds[h[s - 1]] == DEL0 && (s < horizon || (dropHighest && s == horizon))) {
      hidden = false;
      older = 1;
      while (older < s) {
        if (Puts(kinds[h[older - 1]], 0) && !(Op(older, 0) in gone)) { hidden = true; }
        older = older + 1;
      }
      if (!hidden) { gone += (Op(s, 0)); }
    }
    s = s + 1;
  }
  return gone;
}

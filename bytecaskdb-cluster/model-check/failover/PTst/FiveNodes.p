// SPDX-License-Identifier: MIT
// What three nodes do not show about vacuum. Two of them are a majority, so what one
// follower has reported is committed, and no later leader lacks it. Here is one run-up of
// given steps with five nodes, and then everything that can still happen. The mutants and
// the text start alike.

fun FiveNodes(v: tVariant, terms: int, writes: int, runUp: seq[tStep]): tCfg {
  var c: tCfg;
  c = Var(v, terms, writes);
  c.nodes = 5; c.script = runUp;
  return c;
}

fun Then(s: seq[tStep], what: tDo, node: int, arg: int): seq[tStep] {
  s += (sizeof(s), Step(what, node, arg));
  return s;
}

// Three nodes are a majority of five.
fun ThreePromise(s: seq[tStep], a: int, b: int, d: int): seq[tStep] {
  s = Then(s, kPromise, a, 0); s = Then(s, kPromise, b, 0); s = Then(s, kPromise, d, 0);
  return s;
}

fun Copied(s: seq[tStep], node: int, leader: int): seq[tStep] {
  s = Then(s, kCopy, node, leader); s = Then(s, kSwap, node, 0);
  return s;
}

// A bound for vacuum, and a copy that is older than it. m1 to m5 are the markers of the
// terms, 1 to 4 the writes. The copy is from the node that leads again when the bound is
// sent: one from another leader would have been given up.
fun BoundAndOldCopy(): seq[tStep] {
  var s: seq[tStep]; var i: int;
  // Term 1. Node 2 has  m1 1 2 3  like its leader, node 0. Nobody else has the writes.
  // Above committed, the leader sends one uncommitted write per slice, so node 2 pulls 3 times.
  while (i < 3) { s = Then(s, kWrite, 0, 0); i = i + 1; }
  i = 0;
  while (i < 3) { s = Then(s, kPull, 2, 0); i = i + 1; }
  // Term 2. Node 1 leads with  m1 m2. Node 2 has forked, and fetches a copy of that.
  s = Then(s, kRaise, 0, 0);
  s = ThreePromise(s, 1, 3, 4);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 2);
  s = Then(s, kAdopt, 2, 2); s = Then(s, kCopy, 2, 1);
  // Term 3. Node 0 leads with  m1 1 2 3 m3, and node 1 is copied from it. Nodes 3 and 4
  // pull as far as write 3. Node 2 hears nothing of this term.
  s = Then(s, kRaise, 0, 0);
  s = ThreePromise(s, 0, 3, 4);
  s = Then(s, kName, 0, 0); s = Then(s, kPromote, 0, 3);
  s = Then(s, kAdopt, 1, 3); s = Copied(s, 1, 0);
  i = 0;
  while (i < 3) { s = Then(s, kPullOne, 3, 0); s = Then(s, kPullOne, 4, 0); i = i + 1; }
  // Term 4. Node 1 leads again, with  m1 1 2 3 m3 m4. Node 2 goes on with the copy that it
  // has of this leader, and reports its old directory. All have reported position 4 or
  // more, and node 0 is sent the bound 4.
  s = Then(s, kRaise, 0, 0);
  s = ThreePromise(s, 1, 3, 4);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 4);
  s = Then(s, kReport, 3, 1); s = Then(s, kHearPull, 3, 4);
  s = Then(s, kReport, 4, 1); s = Then(s, kHearPull, 4, 4);
  s = Then(s, kAdopt, 2, 4); s = Then(s, kReport, 2, 1); s = Then(s, kHearPull, 2, 4);
  s = Then(s, kAdopt, 0, 4); s = Then(s, kReport, 0, 1); s = Then(s, kHearPull, 0, 4);
  s = Then(s, kPull, 0, 1);
  // Term 5. Node 2 swaps its copy in and leads with  m1 m2 m5. The others are copied from
  // it. Node 4 has position 3, nodes 0 and 1 have write 4 at position 4 too, and node 3 is
  // on its old history.
  s = Then(s, kSwap, 2, 0);
  s = Then(s, kRaise, 0, 0);
  s = ThreePromise(s, 2, 3, 4);
  s = Then(s, kName, 2, 0); s = Then(s, kPromote, 2, 5);
  s = Copied(s, 4, 2);
  s = Then(s, kWrite, 2, 0);
  s = Then(s, kAdopt, 0, 5); s = Copied(s, 0, 2);
  s = Then(s, kAdopt, 1, 5); s = Copied(s, 1, 2);
  // Term 6 begins, and all promise it.
  s = Then(s, kRaise, 0, 0);
  s = ThreePromise(s, 0, 1, 2); s = Then(s, kPromise, 3, 0); s = Then(s, kPromise, 4, 0);
  return s;
}

// The text allows neither vacuum. Node 0 uses the bound of term 4, and then leads. It has
// dropped write 4, which node 4 needs.
fun VacuumedByOldBound(): seq[tStep] {
  var s: seq[tStep];
  s = Then(BoundAndOldCopy(), kVacuum, 0, 0);
  s = Then(s, kName, 0, 0); s = Then(s, kPromote, 0, 6);
  return s;
}

// Node 1 leads again, and uses what was reported to it in term 4.
fun VacuumedByOldReports(): seq[tStep] {
  var s: seq[tStep];
  s = Then(BoundAndOldCopy(), kName, 1, 0); s = Then(s, kPromote, 1, 6);
  s = Then(s, kVacuum, 1, 0);
  return s;
}

// The runs.
fun VacuumOfFive(v: tVariant): tCfg {
  var c: tCfg;
  c = FiveNodes(v, 6, 4, BoundAndOldCopy());
  c.vacuums = 1; c.cuts = true;
  return c;
}

machine TestFiveVacuum { start state S { entry { new World(VacuumOfFive(Reference)); } } }
test tcFiveVacuum [main=TestFiveVacuum]: { TestFiveVacuum, World };
machine TestBoundKept { start state S { entry { var c: tCfg; c = VacuumOfFive(BoundKept); c.script = VacuumedByOldBound(); new World(c); } } }
test tcBoundKept [main=TestBoundKept]: { TestBoundKept, World };
machine TestReportsKept { start state S { entry { var c: tCfg; c = VacuumOfFive(ReportsKept); c.script = VacuumedByOldReports(); new World(c); } } }
test tcReportsKept [main=TestReportsKept]: { TestReportsKept, World };

// 5-node snapshot gap (review 1.1): L (0) writes w1 (pos 2) and w2 (pos 3). F1 (1) pulls
// ahead to pos 3, F2 (2) pulls w1 (pos 2) and reports 2. Quorum is now 2 (L=3, F1=3, F2=2).
// L answers F1's pull with committed = 2. Because slices above committed are split per commit
// unit, F1 holds a snapshot at 2 and immediately shows 2. Without splitting, F1 only took a
// snapshot at 3 and stays stuck at 1 even though it already holds 2.
fun SnapshotGapRun(split: bool): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kWrite, 0, 0);
  s = Then(s, kWrite, 0, 0);
  s = Then(s, kPull, 1, 0);
  if (split) { s = Then(s, kPull, 1, 0); }
  s = Then(s, kHearPull, 1, 1);
  s = Then(s, kPullOne, 2, 0);
  s = Then(s, kHearPull, 2, 1);
  // Committed is now 2; F1 receives committed = 2 on its next pull.
  s = Then(s, kPull, 1, 0);
  s = Then(s, kCheckShows, 1, 2);
  return s;
}

fun SnapshotGapCfg(v: tVariant, split: bool): tCfg {
  var c: tCfg;
  c = FiveNodes(v, 1, 2, SnapshotGapRun(split));
  c.reads = true;
  c.cuts = true;
  c.idle = true;
  return c;
}

machine TestFiveSnapshotGap { start state S { entry { new World(SnapshotGapCfg(Reference, true)); } } }
test tcFiveSnapshotGap [main=TestFiveSnapshotGap]: { TestFiveSnapshotGap, World };
machine TestNoUncommittedSliceSplit { start state S { entry { new World(SnapshotGapCfg(NoUncommittedSliceSplit, false)); } } }
test tcNoUncommittedSliceSplit [main=TestNoUncommittedSliceSplit]: { TestNoUncommittedSliceSplit, World };

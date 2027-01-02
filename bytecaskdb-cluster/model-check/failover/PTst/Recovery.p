// SPDX-License-Identifier: MIT
// > [cluster] *If the record or a majority of the disks is lost*
// What the other rows on a lost record leave out: there the operator brings every node to the
// chosen log before failover starts again. Here the nodes start with the directories they
// have, and the controllers may run as soon as the text lets them. And what the record has
// to keep of earlier terms, so that logs can still be told apart when a majority of the disks
// is lost.

fun Recover(v: tVariant, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Cfg(terms, writes);
  c.variant = v; c.again = true; c.olds = true;
  c.fold = v == Reference;
  return c;
}

fun RecoverDeny(r: tReach, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Recover(Reference, terms, writes);
  c.deny = r; c.fold = false;
  return c;
}

// Node 0 led term 1 and has four writes that nobody else has. Node 1 led term 2, and node 2 has
// its marker, and not its write. The operator takes node 1, which leads the new record. Its
// marker is on node 2 too, so that write is committed now. He need not know that yet.
fun CommittedUnseen(): seq[tStep] {
  var s: seq[tStep]; var i: int;
  while (i < 4) { s = Then(s, kWrite, 0, 0); i = i + 1; }
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 1, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 2);
  s = Then(s, kPull, 2, 1); s = Then(s, kWrite, 1, 0);
  s = Then(s, kStartAgain, 3, 0);
  s = Then(s, kPromote, 1, 3);
  s = Then(s, kPull, 2, 1); s = Then(s, kHearPull, 2, 3);
  return s;
}

// Node 0 leads term 1, and the operator missed it. He takes node 1, which has one write more
// than node 2. Node 2 starts again and pulls another write from node 0.
fun OldLeaderMissed(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kWrite, 0, 0); s = Then(s, kPull, 1, 0);
  s = Then(s, kStartAgain, 0, 0);
  s = Then(s, kWrite, 0, 0); s = Then(s, kPull, 2, 0);
  return s;
}

// Node 1 leads term 2 and node 2 has promised it. The operator missed node 1.
fun LaterLeaderMissed(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 1, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 2);
  s = Then(s, kStartAgain, 1, 0);
  return s;
}

// The text.
machine TestRecover { start state S { entry { new World(Recover(Reference, 2, 1)); } } }
test tcRecover [main=TestRecover]: { TestRecover, World };
machine TestRecoverTail { start state S { entry { var c: tCfg; c = Recover(Reference, 2, 2); c.script = AcknowledgedAndTail(); new World(c); } } }
test tcRecoverTail [main=TestRecoverTail]: { TestRecoverTail, World };
machine TestRecoverForked { start state S { entry { var c: tCfg; c = Recover(Reference, 3, 2); c.restarts = 1; c.script = ThreeHistories(); new World(c); } } }
test tcRecoverForked [main=TestRecoverForked]: { TestRecoverForked, World };
machine TestRecoverRestart { start state S { entry { var c: tCfg; c = Recover(Reference, 2, 1); c.restarts = 1; c.script = NamedInTermTwo(1); new World(c); } } }
test tcRecoverRestart [main=TestRecoverRestart]: { TestRecoverRestart, World };
machine TestRecoverLoss { start state S { entry { var c: tCfg; c = Recover(Reference, 2, 2); c.losses = 1; c.script = AcknowledgedAndTail(); new World(c); } } }
test tcRecoverLoss [main=TestRecoverLoss]: { TestRecoverLoss, World };
machine TestRecoverReads { start state S { entry { var c: tCfg; c = Recover(Reference, 2, 1); c.reads = true; c.script = NamedInTermTwo(1); new World(c); } } }
test tcRecoverReads [main=TestRecoverReads]: { TestRecoverReads, World };
machine TestRecoverRewind { start state S { entry { var c: tCfg; c = Recover(Reference, 2, 2); c.rewind = true; c.script = AcknowledgedAndTail(); new World(c); } } }
test tcRecoverRewind [main=TestRecoverRewind]: { TestRecoverRewind, World };
machine TestRecoverMissed { start state S { entry { var c: tCfg; c = Recover(Reference, 2, 1); c.missed = true; new World(c); } } }
test tcRecoverMissed [main=TestRecoverMissed]: { TestRecoverMissed, World };
machine TestRecoverProceeds { start state S { entry { var c: tCfg; c = Recover(Reference, 2, 2); c.missed = true; c.goesOn = true; c.script = AcknowledgedAndTail(); new World(c); } } }
test tcRecoverProceeds [main=TestRecoverProceeds]: { TestRecoverProceeds, World };

// A rule taken out.
machine TestLostControllerAtOnce { start state S { entry { new World(Recover(LostControllerAtOnce, 2, 1)); } } }
test tcLostControllerAtOnce [main=TestLostControllerAtOnce]: { TestLostControllerAtOnce, World };
machine TestLostFirstTermOne { start state S { entry { var c: tCfg; c = Recover(LostFirstTermOne, 2, 2); c.missed = true; c.script = OldLeaderMissed(); new World(c); } } }
test tcLostFirstTermOne [main=TestLostFirstTermOne]: { TestLostFirstTermOne, World };
machine TestLostFirstTermWaits { start state S { entry { var c: tCfg; c = Recover(LostFirstTermOne, 2, 1); c.missed = true; c.goesOn = true; c.script = LaterLeaderMissed(); new World(c); } } }
test tcLostFirstTermWaits [main=TestLostFirstTermWaits]: { TestLostFirstTermWaits, World };

machine TestLostRedoAsGone { start state S { entry { var c: tCfg; c = Recover(LostRedoAsGone, 2, 5); c.losses = 1; c.script = CommittedUnseen(); new World(c); } } }
test tcLostRedoAsGone [main=TestLostRedoAsGone]: { TestLostRedoAsGone, World };
machine TestRecoverAfterCommit { start state S { entry { var c: tCfg; c = Recover(Reference, 2, 5); c.losses = 1; c.script = CommittedUnseen(); new World(c); } } }
test tcRecoverAfterCommit [main=TestRecoverAfterCommit]: { TestRecoverAfterCommit, World };

// That the model gets there.
machine TestReachRecoverLed { start state S { entry { new World(RecoverDeny(RcRecoverLed, 2, 1)); } } }
test tcReachRecoverLed [main=TestReachRecoverLed]: { TestReachRecoverLed, World };
machine TestReachRedone { start state S { entry { var c: tCfg; c = RecoverDeny(RcRedone, 2, 1); c.restarts = 1; new World(c); } } }
test tcReachRedone [main=TestReachRedone]: { TestReachRedone, World };

// Five nodes, and three disks are lost. Node 0 led term 1 and has three writes that nobody
// else has. Node 1 led term 2, and its write is on nodes 2 and 3 too, and acknowledged. Node 2
// leads term 3, and its marker is on nodes 3 and 4: that is when it prunes. If these three
// lose their disks, nodes 0 and 1 are left, without a marker of term 3.
fun StaleTailOfFive(): seq[tStep] {
  var s: seq[tStep]; var i: int;
  while (i < 3) { s = Then(s, kWrite, 0, 0); i = i + 1; }
  s = Then(s, kRaise, 0, 0);
  s = ThreePromise(s, 1, 2, 3);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 2);
  s = Then(s, kWrite, 1, 0);
  s = Then(s, kPull, 2, 1); s = Then(s, kPull, 3, 1);
  s = Then(s, kHearPull, 2, 2); s = Then(s, kHearPull, 3, 2);
  s = Then(s, kRaise, 0, 0);
  s = ThreePromise(s, 2, 3, 4);
  s = Then(s, kName, 2, 0); s = Then(s, kPromote, 2, 3);
  return s;
}

fun RestOfFive(v: tVariant): tCfg {
  var c: tCfg;
  c = FiveNodes(v, 3, 4, StaleTailOfFive());
  c.recent = 1; c.losses = 3; c.rest = true;
  return c;
}

machine TestRestOfFive { start state S { entry { new World(RestOfFive(Reference)); } } }
test tcRestOfFive [main=TestRestOfFive]: { TestRestOfFive, World };
machine TestPruneAllOlder { start state S { entry { new World(RestOfFive(PruneAllOlder)); } } }
test tcPruneAllOlder [main=TestPruneAllOlder]: { TestPruneAllOlder, World };
machine TestReachRankedRest { start state S { entry { var c: tCfg; c = RestOfFive(Reference); c.deny = RcRankedRest; new World(c); } } }
test tcReachRankedRest [main=TestReachRankedRest]: { TestReachRankedRest, World };

// The same five nodes, and only 0 and 1 have a disk left. The operator takes node 1 and goes on
// with the record there is. That node may restart, or lose its disk, before its new marker is
// on a majority, and he begins again.
fun RecoverRestOfFive(v: tVariant): tCfg {
  var c: tCfg;
  c = RestOfFive(v);
  c.fold = v == Reference; c.again = true; c.olds = true; c.losses = 4; c.restarts = 1; c.terms = 3;
  c.script = Then(c.script, kLoseDisk, 2, 0); c.script = Then(c.script, kLoseDisk, 3, 0);
  c.script = Then(c.script, kLoseDisk, 4, 0); c.script = Then(c.script, kStartAgain, 5, 0);
  return c;
}

machine TestRecoverRestOfFive { start state S { entry { new World(RecoverRestOfFive(Reference)); } } }
test tcRecoverRestOfFive [main=TestRecoverRestOfFive]: { TestRecoverRestOfFive, World };
// Node 1 crashes before it has registered its marker, and the operator begins again.
machine TestLostMarkersDropped { start state S { entry { var c: tCfg; c = RecoverRestOfFive(LostMarkersDropped); c.script = Then(c.script, kPromoteCrash, 1, 4); c.script = Then(c.script, kStartAgain, 5, 0); new World(c); } } }
test tcLostMarkersDropped [main=TestLostMarkersDropped]: { TestLostMarkersDropped, World };

// Elections, with a marker of an earlier term left in the record.
machine TestRecentMarkers { start state S { entry { var c: tCfg; c = Cfg(4, 1); c.recent = 1; new World(c); } } }
test tcRecentMarkers [main=TestRecentMarkers]: { TestRecentMarkers, World };

// The list was changed before the record was lost. Three members and node 2 was removed: the
// list before is the odd one. A write is on nodes 0 and 1, and node 0 has vacuumed.
fun RemovedAndVacuumed(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kChange, 0, 2);
  s = Then(s, kWrite, 0, 0); s = Then(s, kPull, 1, 0); s = Then(s, kHearPull, 1, 1);
  s = Then(s, kVacuum, 0, 0);
  return s;
}

// Two members and node 2 was added: the last list is the odd one. A write is acknowledged, on
// nodes 0 and 2.
fun AddedAndWritten(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kAdd, 2, 0); s = Copied(s, 2, 0); s = Then(s, kHearPull, 2, 1);
  s = Then(s, kChange, 0, 2);
  s = Then(s, kWrite, 0, 0); s = Then(s, kPull, 2, 0); s = Then(s, kHearPull, 2, 1);
  return s;
}

fun RecoverList(v: tVariant, members: int, writes: int): tCfg {
  var c: tCfg;
  c = Recover(v, 2, writes);
  c.nodes = 3; c.members = members; c.changes = 1;
  return c;
}

machine TestRecoverRemoved { start state S { entry { var c: tCfg; c = RecoverList(Reference, 3, 1); c.vacuums = 1; c.script = RemovedAndVacuumed(); new World(c); } } }
test tcRecoverRemoved [main=TestRecoverRemoved]: { TestRecoverRemoved, World };
machine TestRecoverAdded { start state S { entry { var c: tCfg; c = RecoverList(Reference, 2, 1); c.losses = 1; c.script = Then(AddedAndWritten(), kStartAgain, 3, 0); new World(c); } } }
test tcRecoverAdded [main=TestRecoverAdded]: { TestRecoverAdded, World };
machine TestRecoverList { start state S { entry { var c: tCfg; c = RecoverList(Reference, 3, 1); new World(c); } } }
test tcRecoverList [main=TestRecoverList]: { TestRecoverList, World };
machine TestLostOneListStarts { start state S { entry { var c: tCfg; c = RecoverList(LostOneListStarts, 3, 1); c.vacuums = 1; c.script = RemovedAndVacuumed(); new World(c); } } }
test tcLostOneListStarts [main=TestLostOneListStarts]: { TestLostOneListStarts, World };
machine TestLostOneListEmptied { start state S { entry { var c: tCfg; c = RecoverList(LostOneListEmptied, 2, 1); c.losses = 1; c.script = Then(AddedAndWritten(), kStartAgain, 3, 0); new World(c); } } }
test tcLostOneListEmptied [main=TestLostOneListEmptied]: { TestLostOneListEmptied, World };
machine TestReachHeldBack { start state S { entry { var c: tCfg; c = RecoverList(Reference, 3, 1); c.fold = false; c.deny = RcHeldBack; c.vacuums = 1; c.script = RemovedAndVacuumed(); new World(c); } } }
test tcReachHeldBack [main=TestReachHeldBack]: { TestReachHeldBack, World };

// The operator begins again since the chosen leader, which may have registered, cannot lead.
machine TestRecoverNext { start state S { entry { var c: tCfg; c = Recover(Reference, 2, 2); c.unfit = true; c.script = AcknowledgedAndTail(); new World(c); } } }
test tcRecoverNext [main=TestRecoverNext]: { TestRecoverNext, World };
machine TestLostNextByRank { start state S { entry { var c: tCfg; c = Recover(LostNextByRank, 2, 2); c.unfit = true; c.script = AcknowledgedAndTail(); new World(c); } } }
test tcLostNextByRank [main=TestLostNextByRank]: { TestLostNextByRank, World };

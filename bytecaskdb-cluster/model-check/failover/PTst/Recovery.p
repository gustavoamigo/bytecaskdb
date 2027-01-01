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
machine TestRecoverProceeds { start state S { entry { var c: tCfg; c = Recover(Reference, 2, 1); c.missed = true; c.goesOn = true; new World(c); } } }
test tcRecoverProceeds [main=TestRecoverProceeds]: { TestRecoverProceeds, World };

// A rule taken out.
machine TestLostControllerAtOnce { start state S { entry { new World(Recover(LostControllerAtOnce, 2, 1)); } } }
test tcLostControllerAtOnce [main=TestLostControllerAtOnce]: { TestLostControllerAtOnce, World };
machine TestLostFirstTermOne { start state S { entry { var c: tCfg; c = Recover(LostFirstTermOne, 2, 1); c.missed = true; new World(c); } } }
test tcLostFirstTermOne [main=TestLostFirstTermOne]: { TestLostFirstTermOne, World };
machine TestLostFirstTermWaits { start state S { entry { var c: tCfg; c = Recover(LostFirstTermOne, 2, 1); c.missed = true; c.goesOn = true; new World(c); } } }
test tcLostFirstTermWaits [main=TestLostFirstTermWaits]: { TestLostFirstTermWaits, World };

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

// Elections, with a marker of an earlier term left in the record.
machine TestRecentMarkers { start state S { entry { var c: tCfg; c = Cfg(4, 1); c.recent = 1; new World(c); } } }
test tcRecentMarkers [main=TestRecentMarkers]: { TestRecentMarkers, World };

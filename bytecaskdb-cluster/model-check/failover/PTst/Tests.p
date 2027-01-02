// SPDX-License-Identifier: MIT
// Each test case is a machine that starts the World with one configuration. The
// machines are named Test...: the checker does not tell a machine from an enum
// value of the same name.

fun Cfg(terms: int, writes: int): tCfg {
  var c: tCfg;
  c.nodes = 3; c.terms = terms; c.writes = writes; c.fold = true;
  return c;
}

// A variant, or a run that denies a situation: no folding, so that the trace
// keeps the nodes' names.
fun Var(v: tVariant, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Cfg(terms, writes);
  c.variant = v; c.fold = false;
  return c;
}

fun Deny(r: tReach, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Cfg(terms, writes);
  c.deny = r; c.fold = false;
  return c;
}

// Node 0 has writes nobody else has, and node 1 is named for term 2.
fun NamedInTermTwo(writes: int): seq[tStep] {
  var s: seq[tStep];
  s += (0, Step(kRaise, 0, 0));
  s += (1, Step(kPromise, 1, 0));
  s += (2, Step(kPromise, 2, 0));
  s += (3, Step(kName, 1, 0));
  while (writes > 0) { s += (0, Step(kWrite, 0, 0)); writes = writes - 1; }
  return s;
}

// Node 1 leads term 2 and acknowledges a commit, then node 2, named for the
// same term, registers too. Scripted whole: two leaders of one term copy a node
// back and forth for ever.
fun TwoNamedInTermTwo(): seq[tStep] {
  var s: seq[tStep];
  s = NamedInTermTwo(0);
  s += (4, Step(kPromote, 1, 2));
  s += (5, Step(kName, 2, 0));
  s += (6, Step(kAdopt, 0, 2));
  s += (7, Step(kWrite, 1, 0));
  s += (8, Step(kPull, 0, 1));
  s += (9, Step(kHearPull, 0, 2));
  s += (10, Step(kPromote, 2, 2));
  return s;
}

// Node 0 and node 2 have write 1 of term 1, node 2 since it promised term 2. Node 1
// leads that term, has write 2 alone, and node 0 has a copy of it. Node 2 leads term 3.
fun CopyOfTermTwo(): seq[tStep] {
  var s: seq[tStep];
  s += (0, Step(kWrite, 0, 0));
  s += (1, Step(kPull, 2, 0));
  s += (2, Step(kRaise, 0, 0));
  s += (3, Step(kPromise, 1, 0));
  s += (4, Step(kPromise, 2, 0));
  s += (5, Step(kName, 1, 0));
  s += (6, Step(kIngest, 2, 1));
  s += (7, Step(kPromote, 1, 2));
  s += (8, Step(kWrite, 1, 0));
  s += (9, Step(kAdopt, 0, 2));
  s += (10, Step(kCopy, 0, 1));
  s += (11, Step(kRaise, 0, 0));
  s += (12, Step(kPromise, 0, 0));
  s += (13, Step(kPromise, 2, 0));
  s += (14, Step(kName, 2, 0));
  s += (15, Step(kPromote, 2, 3));
  return s;
}

// Node 2 promised term 2 and got write 1 of term 1 after that. Node 1 leads term 2, and
// node 2 has forked and is being copied.
fun TailThenCopy(): seq[tStep] {
  var s: seq[tStep];
  s += (0, Step(kWrite, 0, 0));
  s += (1, Step(kPull, 2, 0));
  s += (2, Step(kRaise, 0, 0));
  s += (3, Step(kPromise, 1, 0));
  s += (4, Step(kPromise, 2, 0));
  s += (5, Step(kName, 1, 0));
  s += (6, Step(kPromote, 1, 2));
  s += (7, Step(kIngest, 2, 1));
  s += (8, Step(kCopy, 2, 1));
  return s;
}

// The same, but node 1 took write 2 before the copy. Then node 0 leads term 3, which node 2
// promised but hears of no leader, and node 1 is copied from it. Node 1 leads term 4 now, so
// the copy that node 2 has of it stays, and node 2 can pull from it: its own log fits.
fun CopyOfTheSameLeader(): seq[tStep] {
  var s: seq[tStep];
  s = TailThenCopy();
  s += (8, Step(kWrite, 1, 0));
  s += (10, Step(kRaise, 0, 0));
  s += (11, Step(kPromise, 0, 0));
  s += (12, Step(kPromise, 2, 0));
  s += (13, Step(kName, 0, 0));
  s += (14, Step(kPromote, 0, 3));
  s += (15, Step(kAdopt, 1, 3));
  s += (16, Step(kCopy, 1, 0));
  s += (17, Step(kSwap, 1, 0));
  s += (18, Step(kRaise, 0, 0));
  s += (19, Step(kPromise, 1, 0));
  s += (20, Step(kPromise, 2, 0));
  s += (21, Step(kName, 1, 0));
  s += (22, Step(kPromote, 1, 4));
  return s;
}

// Write 1 is on every node and acknowledged. Node 0 has write 2 alone, node 1 a
// marker it never registered, node 2 leads term 3.
fun ThreeHistories(): seq[tStep] {
  var s: seq[tStep];
  s += (0, Step(kWrite, 0, 0));
  s += (1, Step(kPull, 1, 0));
  s += (2, Step(kPull, 2, 0));
  s += (3, Step(kHearPull, 1, 1));
  s += (4, Step(kWrite, 0, 0));
  s += (5, Step(kRaise, 0, 0));
  s += (6, Step(kPromise, 1, 0));
  s += (7, Step(kPromise, 2, 0));
  s += (8, Step(kName, 1, 0));
  s += (9, Step(kPromoteCrash, 1, 2));
  s += (10, Step(kRaise, 0, 0));
  s += (11, Step(kPromise, 1, 0));
  s += (12, Step(kPromise, 2, 0));
  s += (13, Step(kName, 2, 0));
  s += (14, Step(kPromote, 2, 3));
  return s;
}

// Write 1 is on nodes 0 and 1 and acknowledged. Node 0 has write 2 alone, and node 1 leads
// term 2: its marker is where the other has write 2.
fun AcknowledgedAndTail(): seq[tStep] {
  var s: seq[tStep];
  s += (0, Step(kWrite, 0, 0));
  s += (1, Step(kPull, 1, 0));
  s += (2, Step(kHearPull, 1, 1));
  s += (3, Step(kWrite, 0, 0));
  s += (4, Step(kRaise, 0, 0));
  s += (5, Step(kPromise, 1, 0));
  s += (6, Step(kPromise, 2, 0));
  s += (7, Step(kName, 1, 0));
  s += (8, Step(kPromote, 1, 2));
  return s;
}

// Node 1 has sent a plan to node 0, which has not applied it yet and leads term 2.
fun RequestedAndNamedAgain(): seq[tStep] {
  var s: seq[tStep];
  s += (0, Step(kSendPlan, 1, 0));
  s += (1, Step(kRaise, 0, 0));
  s += (2, Step(kPromise, 0, 0));
  s += (3, Step(kPromise, 1, 0));
  s += (4, Step(kName, 0, 0));
  s += (5, Step(kPromote, 0, 2));
  return s;
}

// Node 1 has sent a plan to node 0, which has taken it, and it hangs there. Node 2 leads term 2.
fun HungAndReplaced(): seq[tStep] {
  var s: seq[tStep];
  s = Requested(); s = Then(s, kPlanArrives, 0, 0);
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 1, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 2, 0); s = Then(s, kPromote, 2, 2);
  return s;
}

// Node 1 is named for term 2, crashes between its marker and the record, and is promoted again.
// Its log has two markers of that term, and the record holds the second one.
fun PromotedTwice(): seq[tStep] {
  var s: seq[tStep];
  s = NamedInTermTwo(0);
  s = Then(s, kPromoteCrash, 1, 2); s = Then(s, kPromote, 1, 2);
  return s;
}

// One step, so that an instance starts with a write or a lost plan.
fun Written(): seq[tStep] { var s: seq[tStep]; s += (0, Step(kWrite, 0, 0)); return s; }
fun Requested(): seq[tStep] { var s: seq[tStep]; s += (0, Step(kSendPlan, 1, 0)); return s; }

// Node 1 leads term 2. Node 0 has forked, and has a copy that is not swapped in.
fun CopyingInTermTwo(): seq[tStep] {
  var s: seq[tStep];
  s = NamedInTermTwo(1);
  s += (5, Step(kPromote, 1, 2));
  s += (6, Step(kAdopt, 0, 2));
  s += (7, Step(kCopy, 0, 1));
  return s;
}

// Node 1 leads term 2 with a write that nobody else has, and node 0 has begun to copy it. Node
// 2 leads term 3 without that write, and node 1 is copied from it. Then node 1 leads term 4.
fun CopiedFromTwice(): seq[tStep] {
  var s: seq[tStep];
  s = NamedInTermTwo(1);
  s = Then(s, kPromote, 1, 2); s = Then(s, kPull, 2, 1); s = Then(s, kWrite, 1, 0);
  s = Then(s, kAdopt, 0, 2); s = Then(s, kCopy, 0, 1);
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 0, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 2, 0); s = Then(s, kPromote, 2, 3);
  s = Then(s, kAdopt, 1, 3); s = Copied(s, 1, 2);
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 1, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 4);
  return s;
}

// The same, but node 1 restarts when its copy is complete: the next open swaps it in.
fun CopiedFromBeforeARestart(): seq[tStep] {
  var s: seq[tStep];
  s = NamedInTermTwo(1);
  s = Then(s, kPromote, 1, 2); s = Then(s, kPull, 2, 1); s = Then(s, kWrite, 1, 0);
  s = Then(s, kAdopt, 0, 2); s = Then(s, kCopy, 0, 1);
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 0, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 2, 0); s = Then(s, kPromote, 2, 3);
  s = Then(s, kAdopt, 1, 3); s = Then(s, kCopy, 1, 2); s = Then(s, kCopyComplete, 1, 0);
  s = Then(s, kRestart, 1, 0);
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 1, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 4);
  return s;
}

// CopyingInTermTwo, and the copy is complete and has the second name.
fun CopiedInTermTwo(): seq[tStep] {
  var s: seq[tStep];
  s = CopyingInTermTwo();
  s += (8, Step(kCopyComplete, 0, 0));
  return s;
}

// Node 1 leads term 2. Node 0 has forked, its log is longer than that of node 1, and it has a
// copy that is not swapped in.
fun CopyingOverLonger(): seq[tStep] { return Then(ForkedLonger(), kCopy, 0, 1); }

fun ForkedLonger(): seq[tStep] {
  return Then(Then(NamedInTermTwo(2), kPromote, 1, 2), kAdopt, 0, 2);
}

// Node 1 leads term 2, and nobody else has heard of it.
fun LedInTermTwo(): seq[tStep] {
  var s: seq[tStep];
  s = NamedInTermTwo(0);
  s += (4, Step(kPromote, 1, 2));
  return s;
}

// Node 1 leads term 2 and acknowledges a commit that node 2 holds. Then the
// record of term 1 is back, node 2 restarts and follows node 0. Scripted whole:
// two leaders copy a node back and forth for ever.
fun RestoredInTermTwo(): seq[tStep] {
  var s: seq[tStep];
  s = LedInTermTwo();
  s += (5, Step(kWrite, 1, 0));
  s += (6, Step(kPull, 2, 1));
  s += (7, Step(kHearPull, 2, 2));
  s += (8, Step(kRestoreRecord, 0, 0));
  s += (9, Step(kRestart, 2, 0));
  s += (10, Step(kCopy, 2, 0));
  s += (11, Step(kSwap, 2, 0));
  s += (12, Step(kWrite, 0, 0));
  s += (13, Step(kPull, 2, 0));
  s += (14, Step(kHearPull, 2, 1));
  return s;
}

// Node 1 has sent a plan to node 0, which has not applied it yet, and node 2 is
// named for term 2.
fun RequestedAndNamed(): seq[tStep] {
  var s: seq[tStep];
  s = NamedInTermTwo(0);
  s[3] = Step(kName, 2, 0);
  s += (0, Step(kSendPlan, 1, 0));
  return s;
}

// The text: nothing acknowledged is lost.
machine TestCommits { start state S { entry { var c: tCfg; c = Cfg(3, 2); c.lost = true; new World(c); } } }
test tcCommits [main=TestCommits]: { TestCommits, World };
machine TestCommitsInParts { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.cuts = true; new World(c); } } }
test tcCommitsInParts [main=TestCommitsInParts]: { TestCommitsInParts, World };
machine TestFourTerms { start state S { entry { var c: tCfg; c = Cfg(4, 1); new World(c); } } }
test tcFourTerms [main=TestFourTerms]: { TestFourTerms, World };
machine TestRestart { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.restarts = 1; c.lands = true; c.lost = true; new World(c); } } }
test tcRestart [main=TestRestart]: { TestRestart, World };
machine TestDiskLoss { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.losses = 1; c.lost = true; new World(c); } } }
test tcDiskLoss [main=TestDiskLoss]: { TestDiskLoss, World };
machine TestTwoDisks { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.losses = 2; new World(c); } } }
test tcTwoDisks [main=TestTwoDisks]: { TestTwoDisks, World };
machine TestDisksLost { start state S { entry { var c: tCfg; c = Cfg(2, 2); c.losses = 2; c.names = true; c.disks = true; new World(c); } } }
test tcDisksLost [main=TestDisksLost]: { TestDisksLost, World };
machine TestSliceAfterPromise { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.late = true; new World(c); } } }
test tcSliceAfterPromise [main=TestSliceAfterPromise]: { TestSliceAfterPromise, World };
machine TestEngineFails { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.fails = 1; c.lost = true; new World(c); } } }
test tcEngineFails [main=TestEngineFails]: { TestEngineFails, World };
machine TestIngestThrows { start state S { entry { var c: tCfg; c = Cfg(3, 2); c.throws = 1; c.lost = true; new World(c); } } }
test tcIngestThrows [main=TestIngestThrows]: { TestIngestThrows, World };
machine TestIngestThrowsLate { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.throws = 1; c.late = true; new World(c); } } }
test tcIngestThrowsLate [main=TestIngestThrowsLate]: { TestIngestThrowsLate, World };
machine TestCopyNames { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.names = true; c.restarts = 1; c.lost = true; new World(c); } } }
test tcCopyNames [main=TestCopyNames]: { TestCopyNames, World };
machine TestCopyOfTheSameLeader { start state S { entry { var c: tCfg; c = Cfg(5, 2); c.reads = true; c.late = true; c.script = CopyOfTheSameLeader(); new World(c); } } }
test tcCopyOfTheSameLeader [main=TestCopyOfTheSameLeader]: { TestCopyOfTheSameLeader, World };
machine TestCopyGoesOn { start state S { entry { var c: tCfg; c = Cfg(4, 1); c.names = true; c.script = CopyingInTermTwo(); new World(c); } } }
test tcCopyGoesOn [main=TestCopyGoesOn]: { TestCopyGoesOn, World };

// The text: what a read shows, refusals, and catch_up().
machine TestReads { start state S { entry { var c: tCfg; c = Cfg(2, 2); c.reads = true; c.restarts = 1; new World(c); } } }
test tcReads [main=TestReads]: { TestReads, World };
machine TestReadsThreeTerms { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.reads = true; new World(c); } } }
test tcReadsThreeTerms [main=TestReadsThreeTerms]: { TestReadsThreeTerms, World };
machine TestReadsLateSlice { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.reads = true; c.late = true; new World(c); } } }
test tcReadsLateSlice [main=TestReadsLateSlice]: { TestReadsLateSlice, World };
machine TestReadsAndLoss { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.reads = true; c.losses = 1; new World(c); } } }
test tcReadsAndLoss [main=TestReadsAndLoss]: { TestReadsAndLoss, World };
machine TestReadsIngestThrows { start state S { entry { var c: tCfg; c = Cfg(2, 2); c.reads = true; c.throws = 1; new World(c); } } }
test tcReadsIngestThrows [main=TestReadsIngestThrows]: { TestReadsIngestThrows, World };
machine TestRefusal { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.reads = true; c.asks = 1; c.refusals = true; new World(c); } } }
test tcRefusal [main=TestRefusal]: { TestRefusal, World };
machine TestRefusalRestart { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.asks = 1; c.refusals = true; c.restarts = 1; new World(c); } } }
test tcRefusalRestart [main=TestRefusalRestart]: { TestRefusalRestart, World };
machine TestCatchUp { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.reads = true; c.asks = 1; new World(c); } } }
test tcCatchUp [main=TestCatchUp]: { TestCatchUp, World };
machine TestCatchUpRestart { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.reads = true; c.asks = 1; c.restarts = 1; c.script = Written(); new World(c); } } }
test tcCatchUpRestart [main=TestCatchUpRestart]: { TestCatchUpRestart, World };
machine TestUnknown { start state S { entry { var c: tCfg; c = Cfg(2, 0); c.reads = true; c.asks = 1; c.request = true; c.fails = 1; new World(c); } } }
test tcUnknown [main=TestUnknown]: { TestUnknown, World };
machine TestUnknownRestart { start state S { entry { var c: tCfg; c = Cfg(2, 0); c.reads = true; c.asks = 1; c.request = true; c.restarts = 1; c.script = Requested(); new World(c); } } }
test tcUnknownRestart [main=TestUnknownRestart]: { TestUnknownRestart, World };
machine TestUnknownRecordLost { start state S { entry { var c: tCfg; c = Cfg(2, 0); c.reads = true; c.asks = 1; c.request = true; c.script = Requested(); c.lost = true; new World(c); } } }
test tcUnknownRecordLost [main=TestUnknownRecordLost]: { TestUnknownRecordLost, World };

machine TestUnknownHung { start state S { entry { var c: tCfg; c = Cfg(3, 0); c.reads = true; c.asks = 1; c.request = true; c.script = HungAndReplaced(); new World(c); } } }
test tcUnknownHung [main=TestUnknownHung]: { TestUnknownHung, World };

// The text: vacuum.
machine TestVacuum { start state S { entry { var c: tCfg; c = Cfg(3, 0); c.vacuums = 1; new World(c); } } }
test tcVacuum [main=TestVacuum]: { TestVacuum, World };
machine TestVacuumRestart { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.vacuums = 1; c.restarts = 1; new World(c); } } }
test tcVacuumRestart [main=TestVacuumRestart]: { TestVacuumRestart, World };
machine TestVacuumAndLoss { start state S { entry { var c: tCfg; c = Cfg(2, 0); c.vacuums = 1; c.losses = 1; new World(c); } } }
test tcVacuumAndLoss [main=TestVacuumAndLoss]: { TestVacuumAndLoss, World };

// The text: starting to use failover, and starting again after a lost record.
machine TestStart { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.fresh = 1; new World(c); } } }
test tcStart [main=TestStart]: { TestStart, World };
machine TestStartCrash { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.fresh = 1; c.restarts = 1; new World(c); } } }
test tcStartCrash [main=TestStartCrash]: { TestStartCrash, World };
machine TestStartReads { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.fresh = 2; c.reads = true; new World(c); } } }
test tcStartReads [main=TestStartReads]: { TestStartReads, World };
machine TestStartProceeds { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.fresh = 2; c.restarts = 1; c.goesOn = true; new World(c); } } }
test tcStartProceeds [main=TestStartProceeds]: { TestStartProceeds, World };
machine TestAgain { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.names = true; c.again = true; new World(c); } } }
test tcAgain [main=TestAgain]: { TestAgain, World };
machine TestAgainForked { start state S { entry { var c: tCfg; c = Cfg(3, 2); c.again = true; c.restarts = 1; c.script = ThreeHistories(); new World(c); } } }
test tcAgainForked [main=TestAgainForked]: { TestAgainForked, World };
machine TestAgainNext { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.again = true; c.unfit = true; new World(c); } } }
test tcAgainNext [main=TestAgainNext]: { TestAgainNext, World };
machine TestAgainNextTail { start state S { entry { var c: tCfg; c = Cfg(2, 2); c.again = true; c.unfit = true; c.script = AcknowledgedAndTail(); new World(c); } } }
test tcAgainNextTail [main=TestAgainNextTail]: { TestAgainNextTail, World };
machine TestAgainRestart { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.again = true; c.restarts = 1; c.script = NamedInTermTwo(1); new World(c); } } }
test tcAgainRestart [main=TestAgainRestart]: { TestAgainRestart, World };
machine TestAgainFails { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.again = true; c.fails = 1; new World(c); } } }
test tcAgainFails [main=TestAgainFails]: { TestAgainFails, World };
machine TestAgainReads { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.again = true; c.reads = true; c.script = NamedInTermTwo(1); new World(c); } } }
test tcAgainReads [main=TestAgainReads]: { TestAgainReads, World };

// The text: when the failures end, two nodes that are up go on.
machine TestProceeds { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.goesOn = true; new World(c); } } }
test tcProceeds [main=TestProceeds]: { TestProceeds, World };
machine TestProceedsAfterLoss { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.goesOn = true; c.restarts = 1; c.losses = 1; new World(c); } } }
test tcProceedsAfterLoss [main=TestProceedsAfterLoss]: { TestProceedsAfterLoss, World };
machine TestProceedsHung { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.goesOn = true; c.request = true; new World(c); } } }
test tcProceedsHung [main=TestProceedsHung]: { TestProceedsHung, World };
machine TestProceedsDisksLost { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.goesOn = true; c.losses = 2; c.names = true; c.disks = true; new World(c); } } }
test tcProceedsDisksLost [main=TestProceedsDisksLost]: { TestProceedsDisksLost, World };
machine TestProceedsFullDisk { start state S { entry { var c: tCfg; c = Cfg(2, 2); c.goesOn = true; c.fails = 1; c.full = true; new World(c); } } }
test tcProceedsFullDisk [main=TestProceedsFullDisk]: { TestProceedsFullDisk, World };
machine TestProceedsFails { start state S { entry { var c: tCfg; c = Cfg(2, 2); c.goesOn = true; c.fails = 1; new World(c); } } }
test tcProceedsFails [main=TestProceedsFails]: { TestProceedsFails, World };
machine TestProceedsIngestThrows { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.goesOn = true; c.throws = 1; c.losses = 1; new World(c); } } }
test tcProceedsIngestThrows [main=TestProceedsIngestThrows]: { TestProceedsIngestThrows, World };
machine TestCatchUpIdle { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.reads = true; c.idle = true; c.restarts = 1; new World(c); } } }
test tcCatchUpIdle [main=TestCatchUpIdle]: { TestCatchUpIdle, World };
machine TestCatchUpIdleLate { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.reads = true; c.idle = true; c.late = true; new World(c); } } }
test tcCatchUpIdleLate [main=TestCatchUpIdleLate]: { TestCatchUpIdleLate, World };
machine TestCatchUpIdleLoss { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.reads = true; c.idle = true; c.losses = 1; new World(c); } } }
test tcCatchUpIdleLoss [main=TestCatchUpIdleLoss]: { TestCatchUpIdleLoss, World };
machine TestCatchUpIdleFails { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.reads = true; c.idle = true; c.throws = 1; c.fails = 1; new World(c); } } }
test tcCatchUpIdleFails [main=TestCatchUpIdleFails]: { TestCatchUpIdleFails, World };
machine TestBoundIdle { start state S { entry { var c: tCfg; c = Cfg(2, 0); c.reads = true; c.idle = true; c.vacuums = 1; c.restarts = 1; new World(c); } } }
test tcBoundIdle [main=TestBoundIdle]: { TestBoundIdle, World };

// The text, sampled: everything at once.
machine TestSampledAll { start state S { entry { var c: tCfg; c = Cfg(5, 4); c.restarts = 2; c.losses = 1; c.cuts = true; c.late = true; c.reads = true; c.asks = 3; c.refusals = true; c.request = true; c.vacuums = 2; c.fails = 1; c.throws = 1; c.names = true; c.lands = true; c.again = true; new World(c); } } }
test tcSampledAll [main=TestSampledAll]: { TestSampledAll, World };
machine TestSampledProceeds { start state S { entry { var c: tCfg; c = Cfg(4, 3); c.fresh = 2; c.restarts = 2; c.losses = 1; c.cuts = true; c.goesOn = true; c.fails = 1; c.throws = 1; c.names = true; c.lands = true; c.again = true; c.unfit = true; c.disks = true; new World(c); } } }
test tcSampledProceeds [main=TestSampledProceeds]: { TestSampledProceeds, World };

// Without a rule of the term record.
machine TestRegisterUnfenced { start state S { entry { var c: tCfg; c = Var(RegisterUnfenced, 3, 3); c.script = NamedInTermTwo(2); new World(c); } } }
test tcRegisterUnfenced [main=TestRegisterUnfenced]: { TestRegisterUnfenced, World };
machine TestRegisterTwice { start state S { entry { var c: tCfg; c = Var(RegisterTwice, 2, 1); c.script = TwoNamedInTermTwo(); new World(c); } } }
test tcRegisterTwice [main=TestRegisterTwice]: { TestRegisterTwice, World };
machine TestRecogniseAny { start state S { entry { var c: tCfg; c = Var(RecogniseAny, 3, 2); c.lands = true; c.restarts = 1; c.script = NamedInTermTwo(0); new World(c); } } }
test tcRecogniseAny [main=TestRecogniseAny]: { TestRecogniseAny, World };
machine TestRegisterAfterAck { start state S { entry { var c: tCfg; c = Var(RegisterAfterAck, 3, 3); c.script = NamedInTermTwo(2); new World(c); } } }
test tcRegisterAfterAck [main=TestRegisterAfterAck]: { TestRegisterAfterAck, World };
machine TestMarkersPruned { start state S { entry { var c: tCfg; c = Var(MarkersPruned, 3, 1); new World(c); } } }
test tcMarkersPruned [main=TestMarkersPruned]: { TestMarkersPruned, World };
machine TestRecordRestored { start state S { entry { var c: tCfg; c = Var(RecordRestored, 2, 2); c.restarts = 1; c.script = RestoredInTermTwo(); new World(c); } } }
test tcRecordRestored [main=TestRecordRestored]: { TestRecordRestored, World };

// Without a rule of terms, promises and naming.
machine TestReportWithoutPromise { start state S { entry { var c: tCfg; c = Var(ReportWithoutPromise, 2, 1); new World(c); } } }
test tcReportWithoutPromise [main=TestReportWithoutPromise]: { TestReportWithoutPromise, World };
machine TestLeaderKeepsLeading { start state S { entry { var c: tCfg; c = Var(LeaderKeepsLeading, 2, 1); new World(c); } } }
test tcLeaderKeepsLeading [main=TestLeaderKeepsLeading]: { TestLeaderKeepsLeading, World };
machine TestReportOldTerm { start state S { entry { var c: tCfg; c = Var(ReportOldTerm, 2, 1); c.late = true; new World(c); } } }
test tcReportOldTerm [main=TestReportOldTerm]: { TestReportOldTerm, World };
machine TestOldReports { start state S { entry { var c: tCfg; c = Var(OldReports, 3, 1); new World(c); } } }
test tcOldReports [main=TestOldReports]: { TestOldReports, World };
machine TestOnePromise { start state S { entry { var c: tCfg; c = Var(OnePromise, 2, 1); new World(c); } } }
test tcOnePromise [main=TestOnePromise]: { TestOnePromise, World };
machine TestAnyPromised { start state S { entry { var c: tCfg; c = Var(AnyPromised, 2, 1); new World(c); } } }
test tcAnyPromised [main=TestAnyPromised]: { TestAnyPromised, World };
machine TestReportShown { start state S { entry { var c: tCfg; c = Var(ReportShown, 2, 1); c.reads = true; c.restarts = 1; new World(c); } } }
test tcReportShown [main=TestReportShown]: { TestReportShown, World };
machine TestLongestLogWins { start state S { entry { var c: tCfg; c = Var(LongestLogWins, 3, 3); c.script = NamedInTermTwo(2); new World(c); } } }
test tcLongestLogWins [main=TestLongestLogWins]: { TestLongestLogWins, World };
machine TestRankTermOnly { start state S { entry { var c: tCfg; c = Var(RankTermOnly, 2, 1); new World(c); } } }
test tcRankTermOnly [main=TestRankTermOnly]: { TestRankTermOnly, World };
machine TestMarkersOrderLeaders { start state S { entry { var c: tCfg; c = Var(MarkersOrderLeaders, 3, 1); new World(c); } } }
test tcMarkersOrderLeaders [main=TestMarkersOrderLeaders]: { TestMarkersOrderLeaders, World };
machine TestUnknownMarkerLowest { start state S { entry { var c: tCfg; c = Var(UnknownMarkerLowest, 3, 1); new World(c); } } }
test tcUnknownMarkerLowest [main=TestUnknownMarkerLowest]: { TestUnknownMarkerLowest, World };
machine TestUnknownMarkerHighest { start state S { entry { var c: tCfg; c = Var(UnknownMarkerHighest, 4, 1); new World(c); } } }
test tcUnknownMarkerHighest [main=TestUnknownMarkerHighest]: { TestUnknownMarkerHighest, World };
machine TestAnyUnknownCuts { start state S { entry { var c: tCfg; c = Var(AnyUnknownCuts, 3, 1); c.restarts = 1; c.script = PromotedTwice(); new World(c); } } }
test tcAnyUnknownCuts [main=TestAnyUnknownCuts]: { TestAnyUnknownCuts, World };
machine TestBlindAndExtends { start state S { entry { var c: tCfg; c = Var(BlindAndExtends, 3, 1); c.script = NamedInTermTwo(0); new World(c); } } }
test tcBlindAndExtends [main=TestBlindAndExtends]: { TestBlindAndExtends, World };
machine TestNameSick { start state S { entry { var c: tCfg; c = Var(NameSick, 2, 2); c.goesOn = true; c.fails = 1; c.full = true; new World(c); } } }
test tcNameSick [main=TestNameSick]: { TestNameSick, World };
machine TestNameHung { start state S { entry { var c: tCfg; c = Var(NameSick, 2, 1); c.goesOn = true; c.request = true; new World(c); } } }
test tcNameHung [main=TestNameHung]: { TestNameHung, World };
machine TestNeverNamesThem { start state S { entry { var c: tCfg; c = Var(NeverNamesThem, 2, 2); c.goesOn = true; c.fails = 1; new World(c); } } }
test tcNeverNamesThem [main=TestNeverNamesThem]: { TestNeverNamesThem, World };
machine TestSickLeftOut { start state S { entry { var c: tCfg; c = Var(SickLeftOut, 2, 2); c.fails = 1; c.full = true; new World(c); } } }
test tcSickLeftOut [main=TestSickLeftOut]: { TestSickLeftOut, World };

// Without a rule of leading and committing.
machine TestEmptyNodeLeads { start state S { entry { var c: tCfg; c = Var(EmptyNodeLeads, 2, 1); c.losses = 1; new World(c); } } }
test tcEmptyNodeLeads [main=TestEmptyNodeLeads]: { TestEmptyNodeLeads, World };
machine TestResumeAndLead { start state S { entry { var c: tCfg; c = Var(ResumeAndLead, 2, 1); new World(c); } } }
test tcResumeAndLead [main=TestResumeAndLead]: { TestResumeAndLead, World };
machine TestFailedLeaderAnswers { start state S { entry { var c: tCfg; c = Var(FailedLeaderAnswers, 1, 0); c.reads = true; c.asks = 1; c.request = true; c.fails = 1; new World(c); } } }
test tcFailedLeaderAnswers [main=TestFailedLeaderAnswers]: { TestFailedLeaderAnswers, World };
machine TestResumeByHand { start state S { entry { var c: tCfg; c = Var(ResumeByHand, 2, 2); c.goesOn = true; c.fails = 1; new World(c); } } }
test tcResumeByHand [main=TestResumeByHand]: { TestResumeByHand, World };
machine TestPlanOutlivesTerm { start state S { entry { var c: tCfg; c = Var(PlanOutlivesTerm, 3, 0); c.reads = true; c.asks = 1; c.request = true; c.script = HungAndReplaced(); new World(c); } } }
test tcPlanOutlivesTerm [main=TestPlanOutlivesTerm]: { TestPlanOutlivesTerm, World };
machine TestOpenAsLeader { start state S { entry { var c: tCfg; c = Var(OpenAsLeader, 2, 1); c.restarts = 1; new World(c); } } }
test tcOpenAsLeader [main=TestOpenAsLeader]: { TestOpenAsLeader, World };
machine TestAckAlone { start state S { entry { var c: tCfg; c = Var(AckAlone, 2, 1); new World(c); } } }
test tcAckAlone [main=TestAckAlone]: { TestAckAlone, World };
machine TestAckBeforeOwnMarker { start state S { entry { var c: tCfg; c = Var(AckBeforeOwnMarker, 4, 1); c.cuts = true; c.script = NamedInTermTwo(1); new World(c); } } }
test tcAckBeforeOwnMarker [main=TestAckBeforeOwnMarker]: { TestAckBeforeOwnMarker, World };
machine TestCountRefused { start state S { entry { var c: tCfg; c = Var(CountRefused, 3, 3); c.script = NamedInTermTwo(2); new World(c); } } }
test tcCountRefused [main=TestCountRefused]: { TestCountRefused, World };

// Without a rule of what a read shows, or of what a pull carries.
machine TestReadLiveState { start state S { entry { var c: tCfg; c = Var(ReadLiveState, 2, 1); c.reads = true; new World(c); } } }
test tcReadLiveState [main=TestReadLiveState]: { TestReadLiveState, World };
machine TestForkedLearns { start state S { entry { var c: tCfg; c = Var(ForkedLearns, 2, 2); c.reads = true; new World(c); } } }
test tcForkedLearns [main=TestForkedLearns]: { TestForkedLearns, World };
machine TestShownAtOnce { start state S { entry { var c: tCfg; c = Var(ShownAtOnce, 3, 2); c.reads = true; c.late = true; c.script = CopyOfTermTwo(); new World(c); } } }
test tcShownAtOnce [main=TestShownAtOnce]: { TestShownAtOnce, World };
machine TestCopySwappedLate { start state S { entry { var c: tCfg; c = Var(Reference, 3, 2); c.reads = true; c.late = true; c.script = CopyOfTermTwo(); new World(c); } } }
test tcCopySwappedLate [main=TestCopySwappedLate]: { TestCopySwappedLate, World };
machine TestLearnWithoutIngest { start state S { entry { var c: tCfg; c = Var(LearnWithoutIngest, 4, 2); c.reads = true; c.late = true; c.script = CopyOfTheSameLeader(); new World(c); } } }
test tcLearnWithoutIngest [main=TestLearnWithoutIngest]: { TestLearnWithoutIngest, World };
machine TestKeepUnshown { start state S { entry { var c: tCfg; c = Var(KeepUnshown, 2, 2); c.reads = true; new World(c); } } }
test tcKeepUnshown [main=TestKeepUnshown]: { TestKeepUnshown, World };
machine TestReadAllAfterRestart { start state S { entry { var c: tCfg; c = Var(ReadAllAfterRestart, 2, 1); c.reads = true; c.restarts = 1; new World(c); } } }
test tcReadAllAfterRestart [main=TestReadAllAfterRestart]: { TestReadAllAfterRestart, World };
machine TestShowBelowRecovered { start state S { entry { var c: tCfg; c = Var(ShowBelowRecovered, 2, 1); c.reads = true; c.restarts = 1; new World(c); } } }
test tcShowBelowRecovered [main=TestShowBelowRecovered]: { TestShowBelowRecovered, World };
machine TestPullWaitsForEntries { start state S { entry { var c: tCfg; c = Var(PullWaitsForEntries, 1, 1); c.reads = true; c.idle = true; new World(c); } } }
test tcPullWaitsForEntries [main=TestPullWaitsForEntries]: { TestPullWaitsForEntries, World };
machine TestNoMarkerSnapshot { start state S { entry { var c: tCfg; c = Var(NoMarkerSnapshot, 2, 0); c.reads = true; c.idle = true; new World(c); } } }
test tcNoMarkerSnapshot [main=TestNoMarkerSnapshot]: { TestNoMarkerSnapshot, World };
machine TestNoResumeSnapshot { start state S { entry { var c: tCfg; c = Var(NoResumeSnapshot, 1, 1); c.reads = true; c.idle = true; c.throws = 1; new World(c); } } }
test tcNoResumeSnapshot [main=TestNoResumeSnapshot]: { TestNoResumeSnapshot, World };
machine TestToldOnce { start state S { entry { var c: tCfg; c = Var(ToldOnce, 1, 1); c.reads = true; c.idle = true; c.restarts = 1; new World(c); } } }
test tcToldOnce [main=TestToldOnce]: { TestToldOnce, World };
machine TestMovedWhileWaiting { start state S { entry { var c: tCfg; c = Var(MovedWhileWaiting, 1, 1); c.reads = true; c.idle = true; new World(c); } } }
test tcMovedWhileWaiting [main=TestMovedWhileWaiting]: { TestMovedWhileWaiting, World };
machine TestBoundUntold { start state S { entry { var c: tCfg; c = Var(BoundUntold, 1, 1); c.reads = true; c.idle = true; c.vacuums = 1; new World(c); } } }
test tcBoundUntold [main=TestBoundUntold]: { TestBoundUntold, World };
machine TestCarriesAll { start state S { entry { var c: tCfg; c = Var(CarriesAll, 2, 1); c.reads = true; c.idle = true; new World(c); } } }
test tcCarriesAll [main=TestCarriesAll]: { TestCarriesAll, World };

// Without a rule of refusals and of plans that wrote nothing.
machine TestRefusalUnconfirmed { start state S { entry { var c: tCfg; c = Var(RefusalUnconfirmed, 2, 1); c.asks = 1; c.refusals = true; new World(c); } } }
test tcRefusalUnconfirmed [main=TestRefusalUnconfirmed]: { TestRefusalUnconfirmed, World };
machine TestRefusalUncommitted { start state S { entry { var c: tCfg; c = Var(RefusalUncommitted, 2, 1); c.asks = 1; c.refusals = true; new World(c); } } }
test tcRefusalUncommitted [main=TestRefusalUncommitted]: { TestRefusalUncommitted, World };
machine TestRefusalKnownCommit { start state S { entry { var c: tCfg; c = Var(RefusalKnownCommit, 2, 1); c.asks = 1; c.refusals = true; new World(c); } } }
test tcRefusalKnownCommit [main=TestRefusalKnownCommit]: { TestRefusalKnownCommit, World };
machine TestRefusalCheckedLast { start state S { entry { var c: tCfg; c = Var(RefusalCheckedLast, 2, 1); c.asks = 1; c.refusals = true; new World(c); } } }
test tcRefusalCheckedLast [main=TestRefusalCheckedLast]: { TestRefusalCheckedLast, World };

// Without a rule of catch_up() or of a lost reply.
machine TestAnswerUnconfirmed { start state S { entry { var c: tCfg; c = Var(AnswerUnconfirmed, 2, 1); c.reads = true; c.asks = 1; new World(c); } } }
test tcAnswerUnconfirmed [main=TestAnswerUnconfirmed]: { TestAnswerUnconfirmed, World };
machine TestConfirmedEarlier { start state S { entry { var c: tCfg; c = Var(ConfirmedEarlier, 2, 1); c.reads = true; c.asks = 1; new World(c); } } }
test tcConfirmedEarlier [main=TestConfirmedEarlier]: { TestConfirmedEarlier, World };
machine TestConfirmAnyTerm { start state S { entry { var c: tCfg; c = Var(ConfirmAnyTerm, 2, 1); c.reads = true; c.asks = 1; new World(c); } } }
test tcConfirmAnyTerm [main=TestConfirmAnyTerm]: { TestConfirmAnyTerm, World };
machine TestAnswerKnownCommit { start state S { entry { var c: tCfg; c = Var(AnswerKnownCommit, 2, 1); c.reads = true; c.asks = 1; new World(c); } } }
test tcAnswerKnownCommit [main=TestAnswerKnownCommit]: { TestAnswerKnownCommit, World };
machine TestAnswerCommitted { start state S { entry { var c: tCfg; c = Var(AnswerCommitted, 1, 0); c.reads = true; c.asks = 1; c.request = true; new World(c); } } }
test tcAnswerCommitted [main=TestAnswerCommitted]: { TestAnswerCommitted, World };
machine TestAnswerPositionLast { start state S { entry { var c: tCfg; c = Var(AnswerPositionLast, 1, 0); c.reads = true; c.asks = 1; c.request = true; new World(c); } } }
test tcAnswerPositionLast [main=TestAnswerPositionLast]: { TestAnswerPositionLast, World };
machine TestReturnsEarly { start state S { entry { var c: tCfg; c = Var(ReturnsEarly, 2, 1); c.reads = true; c.asks = 1; new World(c); } } }
test tcReturnsEarly [main=TestReturnsEarly]: { TestReturnsEarly, World };
machine TestNoSettle { start state S { entry { var c: tCfg; c = Var(NoSettle, 1, 0); c.reads = true; c.asks = 1; c.request = true; new World(c); } } }
test tcNoSettle [main=TestNoSettle]: { TestNoSettle, World };
machine TestPlanWithoutTerm { start state S { entry { var c: tCfg; c = Var(PlanWithoutTerm, 2, 0); c.reads = true; c.asks = 1; c.request = true; c.script = RequestedAndNamedAgain(); new World(c); } } }
test tcPlanWithoutTerm [main=TestPlanWithoutTerm]: { TestPlanWithoutTerm, World };

// Without a rule of copies, lost disks and restarts.
machine TestEmptyNodeCounts { start state S { entry { var c: tCfg; c = Var(EmptyNodeCounts, 2, 1); c.losses = 1; new World(c); } } }
test tcEmptyNodeCounts [main=TestEmptyNodeCounts]: { TestEmptyNodeCounts, World };
machine TestPartialCopyCounts { start state S { entry { var c: tCfg; c = Var(PartialCopyCounts, 2, 1); c.losses = 1; new World(c); } } }
test tcPartialCopyCounts [main=TestPartialCopyCounts]: { TestPartialCopyCounts, World };
machine TestCopyFromOldLeader { start state S { entry { var c: tCfg; c = Var(StartWithoutAsking, 3, 1); c.losses = 1; c.script = LedInTermTwo(); new World(c); } } }
test tcCopyFromOldLeader [main=TestCopyFromOldLeader]: { TestCopyFromOldLeader, World };
machine TestCopyKeptOnLead { start state S { entry { var c: tCfg; c = Var(CopyKeptOnLead, 4, 1); c.script = CopyingInTermTwo(); new World(c); } } }
test tcCopyKeptOnLead [main=TestCopyKeptOnLead]: { TestCopyKeptOnLead, World };
machine TestCopyKeptOnIngest { start state S { entry { var c: tCfg; c = Var(CopyKeptOnIngest, 5, 2); c.late = true; c.script = CopyOfTheSameLeader(); new World(c); } } }
test tcCopyKeptOnIngest [main=TestCopyKeptOnIngest]: { TestCopyKeptOnIngest, World };
machine TestCopyKeptOnThrow { start state S { entry { var c: tCfg; c = Var(CopyKeptOnThrow, 5, 2); c.throws = 1; c.late = true; c.script = CopyOfTheSameLeader(); new World(c); } } }
test tcCopyKeptOnThrow [main=TestCopyKeptOnThrow]: { TestCopyKeptOnThrow, World };
machine TestCopyWaitsForEver { start state S { entry { var c: tCfg; c = Var(CopyWaitsForEver, 3, 1); c.goesOn = true; c.losses = 1; c.names = true; new World(c); } } }
test tcCopyWaitsForEver [main=TestCopyWaitsForEver]: { TestCopyWaitsForEver, World };
machine TestCopyKeptForAnother { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.variant = CopyKeptForAnother; c.losses = 1; c.names = true; new World(c); } } }
test tcCopyKeptForAnother [main=TestCopyKeptForAnother]: { TestCopyKeptForAnother, World };
machine TestCopyOfTwoDirectories { start state S { entry { var c: tCfg; c = Var(CopyOfTwoDirectories, 4, 3); c.script = CopiedFromTwice(); new World(c); } } }
test tcCopyOfTwoDirectories [main=TestCopyOfTwoDirectories]: { TestCopyOfTwoDirectories, World };
machine TestCopyOfTwoDirectoriesRestart { start state S { entry { var c: tCfg; c = Var(CopyOfTwoDirectories, 4, 3); c.names = true; c.restarts = 1; c.script = CopiedFromBeforeARestart(); new World(c); } } }
test tcCopyOfTwoDirectoriesRestart [main=TestCopyOfTwoDirectoriesRestart]: { TestCopyOfTwoDirectoriesRestart, World };
machine TestCopyOfOneDirectoryRestart { start state S { entry { var c: tCfg; c = Cfg(5, 3); c.names = true; c.restarts = 2; c.script = CopiedFromBeforeARestart(); new World(c); } } }
test tcCopyOfOneDirectoryRestart [main=TestCopyOfOneDirectoryRestart]: { TestCopyOfOneDirectoryRestart, World };
machine TestCopyOfOneDirectory { start state S { entry { var c: tCfg; c = Cfg(5, 3); c.script = CopiedFromTwice(); new World(c); } } }
test tcCopyOfOneDirectory [main=TestCopyOfOneDirectory]: { TestCopyOfOneDirectory, World };
machine TestRenamesUnsynced { start state S { entry { var c: tCfg; c = Var(RenamesUnsynced, 3, 2); c.names = true; c.restarts = 1; c.script = CopiedInTermTwo(); new World(c); } } }
test tcRenamesUnsynced [main=TestRenamesUnsynced]: { TestRenamesUnsynced, World };
machine TestGivenUpUnsynced { start state S { entry { var c: tCfg; c = Var(GivenUpUnsynced, 4, 1); c.names = true; c.restarts = 1; c.script = CopiedInTermTwo(); new World(c); } } }
test tcGivenUpUnsynced [main=TestGivenUpUnsynced]: { TestGivenUpUnsynced, World };
machine TestRemoveForkedCounts { start state S { entry { var c: tCfg; c = Var(RemoveForkedCounts, 3, 2); new World(c); } } }
test tcRemoveForkedCounts [main=TestRemoveForkedCounts]: { TestRemoveForkedCounts, World };
machine TestRemoveForked { start state S { entry { var c: tCfg; c = Var(RemoveForked, 2, 1); c.goesOn = true; new World(c); } } }
test tcRemoveForked [main=TestRemoveForked]: { TestRemoveForked, World };
machine TestStopForked { start state S { entry { var c: tCfg; c = Var(StopForked, 2, 1); c.goesOn = true; new World(c); } } }
test tcStopForked [main=TestStopForked]: { TestStopForked, World };
machine TestOldMachineReturns { start state S { entry { var c: tCfg; c = Var(OldMachineReturns, 2, 1); c.losses = 1; new World(c); } } }
test tcOldMachineReturns [main=TestOldMachineReturns]: { TestOldMachineReturns, World };
machine TestOldMachineEmptied { start state S { entry { var c: tCfg; c = Var(OldMachineEmptied, 2, 1); c.losses = 1; new World(c); } } }
test tcOldMachineEmptied [main=TestOldMachineEmptied]: { TestOldMachineEmptied, World };
machine TestBackupUsed { start state S { entry { var c: tCfg; c = Var(BackupUsed, 2, 1); c.losses = 1; new World(c); } } }
test tcBackupUsed [main=TestBackupUsed]: { TestBackupUsed, World };
machine TestStartWithoutAsking { start state S { entry { var c: tCfg; c = Var(StartWithoutAsking, 2, 1); c.restarts = 1; new World(c); } } }
test tcStartWithoutAsking [main=TestStartWithoutAsking]: { TestStartWithoutAsking, World };

// Without a rule of a majority of lost disks.
machine TestDisksLostRunning { start state S { entry { var c: tCfg; c = Var(DisksLostRunning, 2, 2); c.losses = 2; c.names = true; c.disks = true; new World(c); } } }
test tcDisksLostRunning [main=TestDisksLostRunning]: { TestDisksLostRunning, World };
machine TestDisksLostCopyMissed { start state S { entry { var c: tCfg; c = Var(DisksLostCopyMissed, 2, 1); c.losses = 2; c.names = true; c.disks = true; new World(c); } } }
test tcDisksLostCopyMissed [main=TestDisksLostCopyMissed]: { TestDisksLostCopyMissed, World };

// Without a rule of vacuum.
machine TestRetainMajority { start state S { entry { var c: tCfg; c = Var(RetainMajority, 1, 1); c.vacuums = 1; new World(c); } } }
test tcRetainMajority [main=TestRetainMajority]: { TestRetainMajority, World };
machine TestRetainHeard { start state S { entry { var c: tCfg; c = Var(RetainHeard, 2, 1); c.vacuums = 1; new World(c); } } }
test tcRetainHeard [main=TestRetainHeard]: { TestRetainHeard, World };
machine TestRetainUnbounded { start state S { entry { var c: tCfg; c = Var(RetainUnbounded, 2, 1); c.vacuums = 1; new World(c); } } }
test tcRetainUnbounded [main=TestRetainUnbounded]: { TestRetainUnbounded, World };

// Without a rule of starting to use failover.
machine TestStartBehind { start state S { entry { var c: tCfg; c = Var(StartBehind, 2, 0); c.fresh = 1; new World(c); } } }
test tcStartBehind [main=TestStartBehind]: { TestStartBehind, World };
machine TestStartAlone { start state S { entry { var c: tCfg; c = Var(StartAlone, 2, 0); c.fresh = 1; c.restarts = 1; c.goesOn = true; new World(c); } } }
test tcStartAlone [main=TestStartAlone]: { TestStartAlone, World };
machine TestStartRunning { start state S { entry { var c: tCfg; c = Var(StartRunning, 2, 1); c.fresh = 1; new World(c); } } }
test tcStartRunning [main=TestStartRunning]: { TestStartRunning, World };

// Without a rule of a lost record.
machine TestLostLongest { start state S { entry { var c: tCfg; c = Var(LostLongest, 2, 3); c.lost = true; c.script = NamedInTermTwo(2); new World(c); } } }
test tcLostLongest [main=TestLostLongest]: { TestLostLongest, World };
machine TestLostShowsAbsent { start state S { entry { var c: tCfg; c = Var(LostLongest, 2, 0); c.reads = true; c.asks = 1; c.request = true; c.lost = true; new World(c); } } }
test tcLostShowsAbsent [main=TestLostShowsAbsent]: { TestLostShowsAbsent, World };
machine TestLostAnyMajority { start state S { entry { var c: tCfg; c = Var(LostAnyMajority, 2, 2); c.lost = true; new World(c); } } }
test tcLostAnyMajority [main=TestLostAnyMajority]: { TestLostAnyMajority, World };
machine TestLostPastMarker { start state S { entry { var c: tCfg; c = Var(LostPastMarker, 2, 0); c.reads = true; c.asks = 1; c.request = true; c.lost = true; new World(c); } } }
test tcLostPastMarker [main=TestLostPastMarker]: { TestLostPastMarker, World };
machine TestLostWithoutOne { start state S { entry { var c: tCfg; c = Var(LostWithoutOne, 2, 3); c.lost = true; c.script = NamedInTermTwo(2); new World(c); } } }
test tcLostWithoutOne [main=TestLostWithoutOne]: { TestLostWithoutOne, World };
machine TestLostShorter { start state S { entry { var c: tCfg; c = Var(LostShorter, 2, 1); c.lost = true; new World(c); } } }
test tcLostShorter [main=TestLostShorter]: { TestLostShorter, World };
machine TestLostRunning { start state S { entry { var c: tCfg; c = Var(LostRunning, 2, 1); c.lost = true; new World(c); } } }
test tcLostRunning [main=TestLostRunning]: { TestLostRunning, World };
machine TestLostNextHighest { start state S { entry { var c: tCfg; c = Var(LostNextHighest, 2, 3); c.again = true; c.unfit = true; c.script = NamedInTermTwo(2); new World(c); } } }
test tcLostNextHighest [main=TestLostNextHighest]: { TestLostNextHighest, World };
machine TestLostByList { start state S { entry { var c: tCfg; c = Var(LostByList, 2, 2); c.again = true; c.unfit = true; c.script = AcknowledgedAndTail(); new World(c); } } }
test tcLostByList [main=TestLostByList]: { TestLostByList, World };
machine TestLostChooserRuns { start state S { entry { var c: tCfg; c = Var(LostChooserRuns, 2, 1); c.again = true; new World(c); } } }
test tcLostChooserRuns [main=TestLostChooserRuns]: { TestLostChooserRuns, World };
machine TestLostCopyLeft { start state S { entry { var c: tCfg; c = Var(LostCopyLeft, 2, 2); c.names = true; c.again = true; c.script = CopiedInTermTwo(); new World(c); } } }
test tcLostCopyLeft [main=TestLostCopyLeft]: { TestLostCopyLeft, World };
machine TestLostEmptiedAtOnce { start state S { entry { var c: tCfg; c = Var(LostEmptiedAtOnce, 3, 2); c.again = true; c.restarts = 1; c.script = ThreeHistories(); new World(c); } } }
test tcLostEmptiedAtOnce [main=TestLostEmptiedAtOnce]: { TestLostEmptiedAtOnce, World };
machine TestLostBehind { start state S { entry { var c: tCfg; c = Var(LostBehind, 2, 1); c.again = true; new World(c); } } }
test tcLostBehind [main=TestLostBehind]: { TestLostBehind, World };

// Second line of defence: a rule removed that nothing here breaks without.
machine TestSendBeforeRegister { start state S { entry { var c: tCfg; c = Var(SendBeforeRegister, 3, 1); c.fold = true; new World(c); } } }
test tcSendBeforeRegister [main=TestSendBeforeRegister]: { TestSendBeforeRegister, World };
machine TestRankFromMarker { start state S { entry { var c: tCfg; c = Var(RankFromMarker, 3, 2); c.fold = true; new World(c); } } }
test tcRankFromMarker [main=TestRankFromMarker]: { TestRankFromMarker, World };
machine TestUnknownMarkerExtends { start state S { entry { var c: tCfg; c = Var(UnknownMarkerExtends, 4, 3); c.fold = true; c.script = NamedInTermTwo(2); new World(c); } } }
test tcUnknownMarkerExtends [main=TestUnknownMarkerExtends]: { TestUnknownMarkerExtends, World };
machine TestNameBlindly { start state S { entry { var c: tCfg; c = Var(NameBlindly, 3, 1); c.fold = true; c.script = NamedInTermTwo(0); new World(c); } } }
test tcNameBlindly [main=TestNameBlindly]: { TestNameBlindly, World };
machine TestEmptyConfirms { start state S { entry { var c: tCfg; c = Var(EmptyConfirms, 2, 1); c.asks = 1; c.refusals = true; c.losses = 1; c.fold = true; new World(c); } } }
test tcEmptyConfirms [main=TestEmptyConfirms]: { TestEmptyConfirms, World };
machine TestLearnOldTerm { start state S { entry { var c: tCfg; c = Var(LearnOldTerm, 2, 1); c.reads = true; c.late = true; c.fold = true; new World(c); } } }
test tcLearnOldTerm [main=TestLearnOldTerm]: { TestLearnOldTerm, World };
machine TestCarriesRefused { start state S { entry { var c: tCfg; c = Var(CarriesRefused, 2, 1); c.reads = true; c.idle = true; c.fold = true; new World(c); } } }
test tcCarriesRefused [main=TestCarriesRefused]: { TestCarriesRefused, World };
machine TestCarriesNotIngested { start state S { entry { var c: tCfg; c = Var(CarriesNotIngested, 3, 2); c.reads = true; c.idle = true; c.late = true; c.fold = true; c.script = CopyOfTermTwo(); new World(c); } } }
test tcCarriesNotIngested [main=TestCarriesNotIngested]: { TestCarriesNotIngested, World };
machine TestCarriesOverSwap { start state S { entry { var c: tCfg; c = Var(CarriesOverSwap, 2, 1); c.reads = true; c.idle = true; c.fold = true; new World(c); } } }
test tcCarriesOverSwap [main=TestCarriesOverSwap]: { TestCarriesOverSwap, World };

// The situations that matter are reached: each run denies one.
machine TestReachUnregisteredSpread { start state S { entry { var c: tCfg; c = Deny(RcUnregisteredSpread, 3, 0); c.cuts = true; new World(c); } } }
test tcReachUnregisteredSpread [main=TestReachUnregisteredSpread]: { TestReachUnregisteredSpread, World };
machine TestReachUnknownBelow { start state S { entry { var c: tCfg; c = Deny(RcUnknownBelow, 2, 1); c.restarts = 1; new World(c); } } }
test tcReachUnknownBelow [main=TestReachUnknownBelow]: { TestReachUnknownBelow, World };
machine TestReachNamedBelow { start state S { entry { var c: tCfg; c = Deny(RcNamedBelow, 2, 1); new World(c); } } }
test tcReachNamedBelow [main=TestReachNamedBelow]: { TestReachNamedBelow, World };
machine TestReachNamedInTurn { start state S { entry { var c: tCfg; c = Deny(RcNamedInTurn, 2, 2); c.goesOn = true; c.fails = 1; new World(c); } } }
test tcReachNamedInTurn [main=TestReachNamedInTurn]: { TestReachNamedInTurn, World };
machine TestReachCannotTell { start state S { entry { var c: tCfg; c = Deny(RcCannotTell, 1, 0); c.goesOn = true; c.losses = 1; new World(c); } } }
test tcReachCannotTell [main=TestReachCannotTell]: { TestReachCannotTell, World };
machine TestReachSwappedAtOpen { start state S { entry { var c: tCfg; c = Deny(RcSwappedAtOpen, 2, 1); c.names = true; c.restarts = 1; new World(c); } } }
test tcReachSwappedAtOpen [main=TestReachSwappedAtOpen]: { TestReachSwappedAtOpen, World };
machine TestReachGivenUp { start state S { entry { var c: tCfg; c = Deny(RcGivenUp, 3, 1); c.names = true; new World(c); } } }
test tcReachGivenUp [main=TestReachGivenUp]: { TestReachGivenUp, World };
machine TestReachLateAck { start state S { entry { var c: tCfg; c = Deny(RcLateAck, 2, 1); new World(c); } } }
test tcReachLateAck [main=TestReachLateAck]: { TestReachLateAck, World };
machine TestReachLateSlice { start state S { entry { var c: tCfg; c = Deny(RcLateSlice, 2, 1); c.late = true; new World(c); } } }
test tcReachLateSlice [main=TestReachLateSlice]: { TestReachLateSlice, World };
machine TestReachOldEntryAcked { start state S { entry { var c: tCfg; c = Deny(RcOldEntryAcked, 2, 1); new World(c); } } }
test tcReachOldEntryAcked [main=TestReachOldEntryAcked]: { TestReachOldEntryAcked, World };
machine TestReachThirdTerm { start state S { entry { var c: tCfg; c = Deny(RcThirdTerm, 3, 1); new World(c); } } }
test tcReachThirdTerm [main=TestReachThirdTerm]: { TestReachThirdTerm, World };
machine TestReachCopiedVotes { start state S { entry { var c: tCfg; c = Deny(RcCopiedVotes, 2, 1); c.losses = 1; new World(c); } } }
test tcReachCopiedVotes [main=TestReachCopiedVotes]: { TestReachCopiedVotes, World };
machine TestReachLanded { start state S { entry { var c: tCfg; c = Deny(RcLanded, 2, 0); c.restarts = 1; c.lands = true; new World(c); } } }
test tcReachLanded [main=TestReachLanded]: { TestReachLanded, World };
machine TestReachCameBack { start state S { entry { var c: tCfg; c = Deny(RcCameBack, 2, 1); c.fails = 1; new World(c); } } }
test tcReachCameBack [main=TestReachCameBack]: { TestReachCameBack, World };
machine TestReachPartCameBack { start state S { entry { var c: tCfg; c = Deny(RcPartCameBack, 1, 2); c.throws = 1; new World(c); } } }
test tcReachPartCameBack [main=TestReachPartCameBack]: { TestReachPartCameBack, World };
machine TestReachRefused { start state S { entry { var c: tCfg; c = Deny(RcRefused, 2, 1); c.asks = 1; c.refusals = true; new World(c); } } }
test tcReachRefused [main=TestReachRefused]: { TestReachRefused, World };
machine TestReachRefusedStale { start state S { entry { var c: tCfg; c = Deny(RcRefusedStale, 2, 1); c.asks = 1; c.refusals = true; new World(c); } } }
test tcReachRefusedStale [main=TestReachRefusedStale]: { TestReachRefusedStale, World };
machine TestReachAnsweredLater { start state S { entry { var c: tCfg; c = Deny(RcAnsweredLater, 2, 0); c.reads = true; c.asks = 1; c.request = true; new World(c); } } }
test tcReachAnsweredLater [main=TestReachAnsweredLater]: { TestReachAnsweredLater, World };
machine TestReachAppliedUnknown { start state S { entry { var c: tCfg; c = Deny(RcAppliedUnknown, 1, 0); c.reads = true; c.asks = 1; c.request = true; new World(c); } } }
test tcReachAppliedUnknown [main=TestReachAppliedUnknown]: { TestReachAppliedUnknown, World };
machine TestReachRefusedUnknown { start state S { entry { var c: tCfg; c = Deny(RcRefusedUnknown, 1, 0); c.reads = true; c.asks = 1; c.request = true; new World(c); } } }
test tcReachRefusedUnknown [main=TestReachRefusedUnknown]: { TestReachRefusedUnknown, World };
machine TestReachAbandonedUnknown { start state S { entry { var c: tCfg; c = Deny(RcAbandonedUnknown, 2, 0); c.reads = true; c.asks = 1; c.request = true; c.script = RequestedAndNamed(); new World(c); } } }
test tcReachAbandonedUnknown [main=TestReachAbandonedUnknown]: { TestReachAbandonedUnknown, World };
machine TestReachHung { start state S { entry { var c: tCfg; c = Deny(RcHung, 2, 0); c.reads = true; c.asks = 1; c.request = true; new World(c); } } }
test tcReachHung [main=TestReachHung]: { TestReachHung, World };
machine TestReachHungLeadsAgain { start state S { entry { var c: tCfg; c = Deny(RcHungLeadsAgain, 3, 0); c.reads = true; c.asks = 1; c.request = true; c.script = HungAndReplaced(); new World(c); } } }
test tcReachHungLeadsAgain [main=TestReachHungLeadsAgain]: { TestReachHungLeadsAgain, World };
machine TestReachOtherHistory { start state S { entry { var c: tCfg; c = Deny(RcOtherHistory, 2, 0); c.reads = true; c.asks = 1; c.request = true; new World(c); } } }
test tcReachOtherHistory [main=TestReachOtherHistory]: { TestReachOtherHistory, World };
machine TestReachLostForked { start state S { entry { var c: tCfg; c = Deny(RcLostForked, 3, 2); c.restarts = 1; c.lost = true; c.script = ThreeHistories(); new World(c); } } }
test tcReachLostForked [main=TestReachLostForked]: { TestReachLostForked, World };
machine TestReachLostOneGone { start state S { entry { var c: tCfg; c = Deny(RcLostOneGone, 2, 1); c.lost = true; new World(c); } } }
test tcReachLostOneGone [main=TestReachLostOneGone]: { TestReachLostOneGone, World };
machine TestReachAgainLed { start state S { entry { var c: tCfg; c = Deny(RcAgainLed, 2, 1); c.again = true; new World(c); } } }
test tcReachAgainLed [main=TestReachAgainLed]: { TestReachAgainLed, World };
machine TestReachCopyCounted { start state S { entry { var c: tCfg; c = Deny(RcCopyCounted, 2, 1); c.losses = 2; c.names = true; c.disks = true; new World(c); } } }
test tcReachCopyCounted [main=TestReachCopyCounted]: { TestReachCopyCounted, World };
machine TestReachCopyGoesOn { start state S { entry { var c: tCfg; c = Deny(RcCopyGoesOn, 3, 1); new World(c); } } }
test tcReachCopyGoesOn [main=TestReachCopyGoesOn]: { TestReachCopyGoesOn, World };
machine TestReachCopyOfAnother { start state S { entry { var c: tCfg; c = Deny(RcCopyOfAnother, 3, 1); new World(c); } } }
test tcReachCopyOfAnother [main=TestReachCopyOfAnother]: { TestReachCopyOfAnother, World };

// One node's directories, step by step (PSrc/Dirs.p).
machine TestDirsSteps { start state S { entry { new Dirs((rule = DirText, writes = 3, copies = 2, crashes = 3, empties = 1)); } } }
test tcDirsSteps [main=TestDirsSteps]: { TestDirsSteps, Dirs };
machine TestDirsSyncedAtRemoval { start state S { entry { new Dirs((rule = SyncedAtRemoval, writes = 2, copies = 1, crashes = 1, empties = 0)); } } }
test tcDirsSyncedAtRemoval [main=TestDirsSyncedAtRemoval]: { TestDirsSyncedAtRemoval, Dirs };
machine TestDirsGivenUpSynced { start state S { entry { new Dirs((rule = GivenUpSynced, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsGivenUpSynced [main=TestDirsGivenUpSynced]: { TestDirsGivenUpSynced, Dirs };
machine TestDirsSwapSynced { start state S { entry { new Dirs((rule = SwapSynced, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsSwapSynced [main=TestDirsSwapSynced]: { TestDirsSwapSynced, Dirs };
machine TestDirsGivenUpLate { start state S { entry { new Dirs((rule = GivenUpLate, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsGivenUpLate [main=TestDirsGivenUpLate]: { TestDirsGivenUpLate, Dirs };
machine TestDirsGivenUpInPlace { start state S { entry { new Dirs((rule = GivenUpInPlace, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsGivenUpInPlace [main=TestDirsGivenUpInPlace]: { TestDirsGivenUpInPlace, Dirs };
machine TestDirsRestartGivesUp { start state S { entry { new Dirs((rule = RestartGivesUp, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsRestartGivesUp [main=TestDirsRestartGivesUp]: { TestDirsRestartGivesUp, Dirs };
machine TestDirsReplacedSecond { start state S { entry { new Dirs((rule = ReplacedSecond, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsReplacedSecond [main=TestDirsReplacedSecond]: { TestDirsReplacedSecond, Dirs };
machine TestDirsFetchedSecond { start state S { entry { new Dirs((rule = FetchedSecond, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsFetchedSecond [main=TestDirsFetchedSecond]: { TestDirsFetchedSecond, Dirs };
machine TestDirsRenamedUnsynced { start state S { entry { new Dirs((rule = RenamedUnsynced, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsRenamedUnsynced [main=TestDirsRenamedUnsynced]: { TestDirsRenamedUnsynced, Dirs };
machine TestDirsRemovedUnsynced { start state S { entry { new Dirs((rule = RemovedUnsynced, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsRemovedUnsynced [main=TestDirsRemovedUnsynced]: { TestDirsRemovedUnsynced, Dirs };
machine TestDirsOpenRemoves { start state S { entry { new Dirs((rule = OpenRemovesUnsynced, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsOpenRemoves [main=TestDirsOpenRemoves]: { TestDirsOpenRemoves, Dirs };
machine TestDirsEmptiedAlone { start state S { entry { new Dirs((rule = EmptiedAlone, writes = 1, copies = 1, crashes = 1, empties = 1)); } } }
test tcDirsEmptiedAlone [main=TestDirsEmptiedAlone]: { TestDirsEmptiedAlone, Dirs };
machine TestDirsWithoutStoreIgnores { start state S { entry { new Dirs((rule = WithoutStoreIgnores, writes = 2, copies = 2, crashes = 2, empties = 0)); } } }
test tcDirsWithoutStoreIgnores [main=TestDirsWithoutStoreIgnores]: { TestDirsWithoutStoreIgnores, Dirs };
machine TestDirsWithoutStoreSwaps { start state S { entry { new Dirs((rule = WithoutStoreSwaps, writes = 2, copies = 2, crashes = 3, empties = 0)); } } }
test tcDirsWithoutStoreSwaps [main=TestDirsWithoutStoreSwaps]: { TestDirsWithoutStoreSwaps, Dirs };
machine TestDirsOldNotCleared { start state S { entry { new Dirs((rule = OldNotCleared, writes = 2, copies = 2, crashes = 1, empties = 0)); } } }
test tcDirsOldNotCleared [main=TestDirsOldNotCleared]: { TestDirsOldNotCleared, Dirs };
machine TestDirsReached { start state S { entry { new Dirs((rule = DirReached, writes = 1, copies = 1, crashes = 1, empties = 0)); } } }
test tcDirsReached [main=TestDirsReached]: { TestDirsReached, Dirs };

// Node 0 writes w1; nodes 1 and 2 ingest w1 before learning it committed (so
// shows[1] == 1); node 1 is then promoted in term 2 while nodes 0 and 2 hold
// w1 at pos 2 (so RetainAfter(1) reaches 2 > shows[1] == 1 before m2 commits).
fun PromotedAboveShows(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kWrite, 0, 0);
  s = Then(s, kPull, 1, 0);
  s = Then(s, kPull, 2, 0);
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 1, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 2);
  return s;
}

// Offline tail rewind via DB::truncate_after (PSrc/World.p).
machine TestRewind { start state S { entry { var c: tCfg; c = Cfg(3, 2); c.rewind = true; c.restarts = 1; new World(c); } } }
test tcRewind [main=TestRewind]: { TestRewind, World };
machine TestRewindReads { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.rewind = true; c.reads = true; c.asks = 1; new World(c); } } }
test tcRewindReads [main=TestRewindReads]: { TestRewindReads, World };
machine TestRewindVacuum { start state S { entry { var c: tCfg; c = Cfg(2, 1); c.rewind = true; c.reads = true; c.vacuums = 1; c.restarts = 1; new World(c); } } }
test tcRewindVacuum [main=TestRewindVacuum]: { TestRewindVacuum, World };
machine TestRewindVacuumPromoted { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.rewind = true; c.reads = true; c.vacuums = 1; c.script = PromotedAboveShows(); new World(c); } } }
test tcRewindVacuumPromoted [main=TestRewindVacuumPromoted]: { TestRewindVacuumPromoted, World };
// Node 1 promised with the write that it has from node 0, and leads term 2. Then it rewinds
// against node 0, which still leads term 1 and has written more, and loses its marker. A write
// after that could also show that two histories are mixed (E1), so there is none.
fun RewoundToOldLeader(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kWrite, 0, 0); s = Then(s, kPull, 1, 0); s = Then(s, kWrite, 0, 0);
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 1, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 2);
  s = Then(s, kRewind, 1, 0);
  return s;
}

machine TestRewindUnregistered { start state S { entry { var c: tCfg; c = Var(RewindUnregistered, 3, 2); c.rewind = true; c.script = RewoundToOldLeader(); new World(c); } } }
test tcRewindUnregistered [main=TestRewindUnregistered]: { TestRewindUnregistered, World };
machine TestRewindPastVacuum { start state S { entry { var c: tCfg; c = Var(RewindPastVacuum, 2, 1); c.rewind = true; c.vacuums = 1; new World(c); } } }
test tcRewindPastVacuum [main=TestRewindPastVacuum]: { TestRewindPastVacuum, World };
machine TestVacuumUnclamped { start state S { entry { var c: tCfg; c = Var(VacuumUnclamped, 3, 1); c.rewind = true; c.reads = true; c.vacuums = 1; c.script = PromotedAboveShows(); new World(c); } } }
test tcVacuumUnclamped [main=TestVacuumUnclamped]: { TestVacuumUnclamped, World };
machine TestReachRewound { start state S { entry { var c: tCfg; c = Deny(RcRewound, 2, 1); c.rewind = true; new World(c); } } }
test tcReachRewound [main=TestReachRewound]: { TestReachRewound, World };

// A position and a marker that are not of one directory.
machine TestPullAcrossSwap { start state S { entry { var c: tCfg; c = Var(PullAcrossSwap, 3, 3); c.script = CopyingOverLonger(); new World(c); } } }
test tcPullAcrossSwap [main=TestPullAcrossSwap]: { TestPullAcrossSwap, World };
machine TestPromiseAcrossSwap { start state S { entry { var c: tCfg; c = Var(PromiseAcrossSwap, 3, 3); c.script = CopyingOverLonger(); new World(c); } } }
test tcPromiseAcrossSwap [main=TestPromiseAcrossSwap]: { TestPromiseAcrossSwap, World };
machine TestPromiseAcrossRewind { start state S { entry { var c: tCfg; c = Var(PromiseAcrossSwap, 3, 3); c.rewind = true; c.script = ForkedLonger(); new World(c); } } }
test tcPromiseAcrossRewind [main=TestPromiseAcrossRewind]: { TestPromiseAcrossRewind, World };
machine TestReportAcrossSwap { start state S { entry { var c: tCfg; c = Cfg(3, 3); c.script = CopyingOverLonger(); new World(c); } } }
test tcReportAcrossSwap [main=TestReportAcrossSwap]: { TestReportAcrossSwap, World };

// SPDX-License-Identifier: MIT
// What Ack::Caller promises when the leader is replaced. With three nodes the write is on a
// majority, so any node that may be named has it. With four, the two nodes without it are
// no majority. With five they are, and it depends on whom the chooser hears and names.

fun Caller(v: tVariant, nodes: int, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Cfg(terms, writes);
  c.variant = v; c.fold = v == Reference || v == NameAnyEligible; c.nodes = nodes; c.caller = true;
  return c;
}

// A follower's commit, and nothing excuses its loss.
fun Here(v: tVariant, nodes: int, terms: int, writes: int, heard: bool): tCfg {
  var c: tCfg;
  c = Caller(v, nodes, terms, writes);
  c.here = true; c.heard = heard;
  return c;
}

fun CallerDeny(r: tReach, nodes: int): tCfg {
  var c: tCfg;
  c = Caller(Reference, nodes, 2, 1);
  c.deny = r; c.fold = false;
  return c;
}

// Node 1 leads term 2. Its marker is on a majority, so the record has lost the one of term 1.
// It has write 1, which nobody else has yet, and nodes 0 and 4 have not heard of the term.
fun LedByThree(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kRaise, 0, 0);
  s = ThreePromise(s, 1, 2, 3);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 2);
  s = Then(s, kPull, 2, 1); s = Then(s, kHearPull, 2, 2);
  s = Then(s, kPull, 3, 1); s = Then(s, kHearPull, 3, 2);
  s = Then(s, kWrite, 1, 0);
  return s;
}

// commit() returned on node 3, which is being added and is not asked for a promise.
fun CalledByJoiner(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kWrite, 0, 0);
  s = Then(s, kAdd, 3, 0); s = Then(s, kCopy, 3, 0); s = Then(s, kSwap, 3, 0);
  s = Then(s, kHearPull, 3, 1);
  s = Then(s, kCallerReturns, 3, 0);
  return s;
}

// commit() has returned on node 1. Node 3 has the slice too, and is still in ingest().
fun PulledByTwo(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kWrite, 0, 0);
  s = Then(s, kPull, 1, 0); s = Then(s, kIngest, 1, 1);
  s = Then(s, kCallerReturns, 1, 0);
  s = Then(s, kPull, 3, 0);
  s = Then(s, kRaise, 0, 0);
  return s;
}

machine TestCallerThree { start state S { entry { var c: tCfg; c = Here(NameAnyEligible, 3, 3, 1, false); c.late = true; new World(c); } } }
test tcCallerThree [main=TestCallerThree]: { TestCallerThree, World };
machine TestCallerFour { start state S { entry { var c: tCfg; c = Here(NameAnyEligible, 4, 2, 1, false); c.late = true; new World(c); } } }
test tcCallerFour [main=TestCallerFour]: { TestCallerFour, World };
machine TestCallerOfFiveLate { start state S { entry { var c: tCfg; c = Caller(Reference, 5, 2, 1); c.late = true; c.script = PulledByTwo(); new World(c); } } }
test tcCallerOfFiveLate [main=TestCallerOfFiveLate]: { TestCallerOfFiveLate, World };
machine TestCallerOfFive { start state S { entry { new World(Caller(Reference, 5, 2, 1)); } } }
test tcCallerOfFive [main=TestCallerOfFive]: { TestCallerOfFive, World };
machine TestCallerOfFiveAgain { start state S { entry { var c: tCfg; c = Caller(Reference, 5, 3, 1); c.script = LedByThree(); new World(c); } } }
test tcCallerOfFiveAgain [main=TestCallerOfFiveAgain]: { TestCallerOfFiveAgain, World };
machine TestCallerRestart { start state S { entry { var c: tCfg; c = Here(NameAnyEligible, 3, 3, 1, false); c.restarts = 1; c.lands = true; new World(c); } } }
test tcCallerRestart [main=TestCallerRestart]: { TestCallerRestart, World };
machine TestCallerLeaderLost { start state S { entry { new World(Here(Reference, 5, 2, 1, true)); } } }
test tcCallerLeaderLost [main=TestCallerLeaderLost]: { TestCallerLeaderLost, World };

machine TestCallerAnyTerm { start state S { entry { var c: tCfg; c = Here(CallerAnyTerm, 3, 2, 1, false); c.late = true; new World(c); } } }
test tcCallerAnyTerm [main=TestCallerAnyTerm]: { TestCallerAnyTerm, World };
machine TestCallerAnyNamed { start state S { entry { var c: tCfg; c = Here(NameAnyEligible, 5, 2, 1, true); c.fold = false; new World(c); } } }
test tcCallerAnyNamed [main=TestCallerAnyNamed]: { TestCallerAnyNamed, World };
machine TestCallerNotHeard { start state S { entry { new World(Here(NameAtMajority, 5, 2, 1, true)); } } }
test tcCallerNotHeard [main=TestCallerNotHeard]: { TestCallerNotHeard, World };

machine TestReachCallerLost { start state S { entry { new World(CallerDeny(RcCallerLost, 3)); } } }
test tcReachCallerLost [main=TestReachCallerLost]: { TestReachCallerLost, World };
machine TestReachCallerLate { start state S { entry { new World(CallerDeny(RcCallerLate, 5)); } } }
test tcReachCallerLate [main=TestReachCallerLate]: { TestReachCallerLate, World };
// The chooser waits for the caller, as in tcCallerLeaderLost: a caller that is cut off may
// return too late, and with c.here that loss is a C1, which the search may meet first.
machine TestReachCallerKept { start state S { entry { var c: tCfg; c = CallerDeny(RcCallerKept, 5); c.here = true; c.heard = true; new World(c); } } }
test tcReachCallerKept [main=TestReachCallerKept]: { TestReachCallerKept, World };
machine TestReachCallerJoins { start state S { entry { var c: tCfg; c = CallerDeny(RcCallerLost, 4); c.members = 3; c.changes = 1; c.script = CalledByJoiner(); new World(c); } } }
test tcReachCallerJoins [main=TestReachCallerJoins]: { TestReachCallerJoins, World };

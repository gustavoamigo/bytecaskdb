// SPDX-License-Identifier: MIT
// Messages that are delivered twice, the second time at any later moment. *What the
// transport must guarantee* in cluster_design.md: "A request arrives at most once, or
// never."

fun TwiceCfg(repeats: int, terms: int, writes: int): tCfg { var c: tCfg; c = Cfg(terms, writes); c.repeats = repeats; return c; }

fun TwiceDeny(r: tReach, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Deny(r, terms, writes);
  c.repeats = 1;
  return c;
}

// Node 3 is being added and has its copy. Two writes are on nodes 0 and 1 and acknowledged.
// The pull with which node 1 reported the first one will come again.
fun EarlierPullKept(): seq[tStep] {
  var s: seq[tStep];
  s = Joined(s);
  s = Then(s, kWrite, 0, 0); s = Then(s, kPull, 1, 0);
  s = Then(s, kKeepPull, 1, 1); s = Then(s, kHearPull, 1, 1);
  s = Then(s, kWrite, 0, 0); s = Then(s, kPull, 1, 0); s = Then(s, kHearPull, 1, 1);
  return s;
}

// The same request for a copy of node 3 comes twice. It has its copy and has reported it, and
// the change that adds it is on its way.
fun JoiningAgain(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kAdd, 3, 0); s = Then(s, kKeepCopy, 3, 0);
  s = Copied(s, 3, 0); s = Then(s, kHearPull, 3, 1);
  return s;
}

// The text, and a transport that delivers twice.
machine TestTwiceCommits { start state S { entry { var c: tCfg; c = TwiceCfg(2, 3, 1); new World(c); } } }
test tcTwiceCommits [main=TestTwiceCommits]: { TestTwiceCommits, World };
machine TestTwiceTwoWrites { start state S { entry { var c: tCfg; c = TwiceCfg(1, 2, 2); c.lost = true; new World(c); } } }
test tcTwiceTwoWrites [main=TestTwiceTwoWrites]: { TestTwiceTwoWrites, World };
machine TestTwiceRestart { start state S { entry { var c: tCfg; c = TwiceCfg(1, 3, 1); c.restarts = 1; new World(c); } } }
test tcTwiceRestart [main=TestTwiceRestart]: { TestTwiceRestart, World };
machine TestTwiceLoss { start state S { entry { var c: tCfg; c = TwiceCfg(1, 3, 1); c.losses = 1; new World(c); } } }
test tcTwiceLoss [main=TestTwiceLoss]: { TestTwiceLoss, World };
machine TestTwiceTwoDisks { start state S { entry { var c: tCfg; c = TwiceCfg(1, 2, 1); c.losses = 2; new World(c); } } }
test tcTwiceTwoDisks [main=TestTwiceTwoDisks]: { TestTwiceTwoDisks, World };
machine TestTwiceReads { start state S { entry { var c: tCfg; c = TwiceCfg(1, 2, 1); c.reads = true; c.restarts = 1; new World(c); } } }
test tcTwiceReads [main=TestTwiceReads]: { TestTwiceReads, World };
machine TestTwiceReadsLateSlice { start state S { entry { var c: tCfg; c = TwiceCfg(1, 2, 1); c.reads = true; c.late = true; new World(c); } } }
test tcTwiceReadsLateSlice [main=TestTwiceReadsLateSlice]: { TestTwiceReadsLateSlice, World };
machine TestTwiceCatchUp { start state S { entry { var c: tCfg; c = TwiceCfg(1, 2, 1); c.reads = true; c.asks = 1; new World(c); } } }
test tcTwiceCatchUp [main=TestTwiceCatchUp]: { TestTwiceCatchUp, World };
machine TestTwiceIdle { start state S { entry { var c: tCfg; c = TwiceCfg(1, 2, 1); c.reads = true; c.idle = true; new World(c); } } }
test tcTwiceIdle [main=TestTwiceIdle]: { TestTwiceIdle, World };
machine TestTwiceVacuum { start state S { entry { var c: tCfg; c = TwiceCfg(1, 2, 1); c.vacuums = 1; new World(c); } } }
test tcTwiceVacuum [main=TestTwiceVacuum]: { TestTwiceVacuum, World };
machine TestTwiceVacuumLoss { start state S { entry { var c: tCfg; c = TwiceCfg(1, 2, 0); c.vacuums = 1; c.losses = 1; new World(c); } } }
test tcTwiceVacuumLoss [main=TestTwiceVacuumLoss]: { TestTwiceVacuumLoss, World };
machine TestTwiceMembers { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 1); c.repeats = 1; new World(c); } } }
test tcTwiceMembers [main=TestTwiceMembers]: { TestTwiceMembers, World };
machine TestTwiceMembersVacuum { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 1, 1); c.unsure = true; c.vacuums = 1; c.repeats = 1; c.script = JoiningAgain(); new World(c); } } }
test tcTwiceMembersVacuum [main=TestTwiceMembersVacuum]: { TestTwiceMembersVacuum, World };
machine TestTwiceMembersAgain { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 1, 1); c.vacuums = 1; c.repeats = 1; new World(c); } } }
test tcTwiceMembersAgain [main=TestTwiceMembersAgain]: { TestTwiceMembersAgain, World };
machine TestTwiceMembersLoss { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 1); c.losses = 1; c.repeats = 1; new World(c); } } }
test tcTwiceMembersLoss [main=TestTwiceMembersLoss]: { TestTwiceMembersLoss, World };
machine TestTwiceMembersProceed { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 1); c.goesOn = true; c.repeats = 1; new World(c); } } }
test tcTwiceMembersProceed [main=TestTwiceMembersProceed]: { TestTwiceMembersProceed, World };
machine TestTwiceHandover { start state S { entry { var c: tCfg; c = HandCfg(1, 3, 1); c.repeats = 1; new World(c); } } }
test tcTwiceHandover [main=TestTwiceHandover]: { TestTwiceHandover, World };

// Without a rule.
machine TestCopyAnswered { start state S { entry { var c: tCfg; c = Var(CopyAnswered, 2, 1); c.losses = 2; c.repeats = 1; new World(c); } } }
test tcCopyAnswered [main=TestCopyAnswered]: { TestCopyAnswered, World };
machine TestJoinerRaised { start state S { entry { var c: tCfg; c = ListVar(JoinerRaised, 4, 3, 1, 1, 1); c.unsure = true; c.vacuums = 1; c.repeats = 1; c.script = JoiningAgain(); new World(c); } } }
test tcJoinerRaised [main=TestJoinerRaised]: { TestJoinerRaised, World };
machine TestLowerPullCounts { start state S { entry { var c: tCfg; c = ListVar(LowerPullCounts, 4, 3, 2, 2, 2); c.repeats = 1; c.cuts = true; c.script = EarlierPullKept(); new World(c); } } }
test tcLowerPullCounts [main=TestLowerPullCounts]: { TestLowerPullCounts, World };

// The situations that matter are reached.
machine TestReachPullAgain { start state S { entry { var c: tCfg; c = TwiceDeny(RcPullAgain, 2, 1); new World(c); } } }
test tcReachPullAgain [main=TestReachPullAgain]: { TestReachPullAgain, World };
machine TestReachSliceAgain { start state S { entry { var c: tCfg; c = TwiceDeny(RcSliceAgain, 2, 1); new World(c); } } }
test tcReachSliceAgain [main=TestReachSliceAgain]: { TestReachSliceAgain, World };
machine TestReachCopyAgain { start state S { entry { var c: tCfg; c = TwiceDeny(RcCopyAgain, 2, 1); new World(c); } } }
test tcReachCopyAgain [main=TestReachCopyAgain]: { TestReachCopyAgain, World };

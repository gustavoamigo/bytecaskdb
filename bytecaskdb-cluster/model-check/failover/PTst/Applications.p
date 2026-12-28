// SPDX-License-Identifier: MIT
// An application that keeps a snapshot from db(): a plan on it, and wait() for its position.
// *What `snapshot()` and `db()` guarantee* in cluster_design.md, under failover.

fun BaseCfg(terms: int, writes: int): tCfg { var c: tCfg; c = Cfg(terms, writes); c.base = true; return c; }

fun BaseVar(v: tVariant, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Var(v, terms, writes);
  c.base = true;
  return c;
}

fun BaseDeny(r: tReach, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Deny(r, terms, writes);
  c.base = true;
  return c;
}

// Node 0 has write 1 alone, and has checked a plan on it. Node 1 leads term 2, and node 0 is
// copied from it. The plan hangs on node 0.
fun CheckedAndCopied(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kWrite, 0, 0); s = Then(s, kTake, 0, 0); s = Then(s, kCheckBase, 0, 0);
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 1, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 2);
  s = Then(s, kAdopt, 0, 2); s = Copied(s, 0, 1);
  return s;
}

// The snapshot has write 1, which is on node 0 alone.
fun WrittenAndTaken(): seq[tStep] { return Then(Written(), kTake, 0, 0); }

// The text.
machine TestBase { start state S { entry { var c: tCfg; c = BaseCfg(3, 1); new World(c); } } }
test tcBase [main=TestBase]: { TestBase, World };
machine TestBaseTwoWrites { start state S { entry { var c: tCfg; c = BaseCfg(2, 2); c.lost = true; new World(c); } } }
test tcBaseTwoWrites [main=TestBaseTwoWrites]: { TestBaseTwoWrites, World };
machine TestBaseRestart { start state S { entry { var c: tCfg; c = BaseCfg(2, 1); c.restarts = 1; new World(c); } } }
test tcBaseRestart [main=TestBaseRestart]: { TestBaseRestart, World };
machine TestBaseLoss { start state S { entry { var c: tCfg; c = BaseCfg(2, 1); c.losses = 1; new World(c); } } }
test tcBaseLoss [main=TestBaseLoss]: { TestBaseLoss, World };
machine TestBaseFails { start state S { entry { var c: tCfg; c = BaseCfg(2, 1); c.fails = 1; c.late = true; new World(c); } } }
test tcBaseFails [main=TestBaseFails]: { TestBaseFails, World };
machine TestBaseHung { start state S { entry { var c: tCfg; c = BaseCfg(4, 1); c.script = CheckedAndCopied(); new World(c); } } }
test tcBaseHung [main=TestBaseHung]: { TestBaseHung, World };
machine TestBaseWait { start state S { entry { var c: tCfg; c = BaseCfg(2, 1); c.reads = true; c.lost = true; new World(c); } } }
test tcBaseWait [main=TestBaseWait]: { TestBaseWait, World };
machine TestBaseWaitThreeTerms { start state S { entry { var c: tCfg; c = BaseCfg(3, 1); c.reads = true; c.script = WrittenAndTaken(); new World(c); } } }
test tcBaseWaitThreeTerms [main=TestBaseWaitThreeTerms]: { TestBaseWaitThreeTerms, World };
machine TestBaseWaitRestart { start state S { entry { var c: tCfg; c = BaseCfg(2, 1); c.reads = true; c.restarts = 1; c.script = WrittenAndTaken(); new World(c); } } }
test tcBaseWaitRestart [main=TestBaseWaitRestart]: { TestBaseWaitRestart, World };
machine TestBaseWaitLoss { start state S { entry { var c: tCfg; c = BaseCfg(2, 1); c.reads = true; c.losses = 1; c.script = WrittenAndTaken(); new World(c); } } }
test tcBaseWaitLoss [main=TestBaseWaitLoss]: { TestBaseWaitLoss, World };
machine TestBaseMembers { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 1, 2, 1); c.unsure = true; c.reads = true; c.base = true; new World(c); } } }
test tcBaseMembers [main=TestBaseMembers]: { TestBaseMembers, World };

// Without a rule.
machine TestBaseBySequence { start state S { entry { var c: tCfg; c = BaseVar(BaseBySequence, 2, 2); new World(c); } } }
test tcBaseBySequence [main=TestBaseBySequence]: { TestBaseBySequence, World };
machine TestBaseCheckKept { start state S { entry { var c: tCfg; c = BaseVar(PlanOutlivesTerm, 3, 1); c.script = CheckedAndCopied(); new World(c); } } }
test tcBaseCheckKept [main=TestBaseCheckKept]: { TestBaseCheckKept, World };
machine TestWaitOnHeld { start state S { entry { var c: tCfg; c = BaseVar(WaitOnHeld, 2, 1); c.reads = true; new World(c); } } }
test tcWaitOnHeld [main=TestWaitOnHeld]: { TestWaitOnHeld, World };
machine TestWaitBySequence { start state S { entry { var c: tCfg; c = BaseVar(WaitBySequence, 2, 1); c.reads = true; new World(c); } } }
test tcWaitBySequence [main=TestWaitBySequence]: { TestWaitBySequence, World };
machine TestWaitBelow { start state S { entry { var c: tCfg; c = BaseVar(WaitBelow, 2, 1); c.reads = true; new World(c); } } }
test tcWaitBelow [main=TestWaitBelow]: { TestWaitBelow, World };

// The situations that matter are reached.
machine TestReachBaseRefused { start state S { entry { var c: tCfg; c = BaseDeny(RcBaseRefused, 2, 1); new World(c); } } }
test tcReachBaseRefused [main=TestReachBaseRefused]: { TestReachBaseRefused, World };
machine TestReachBaseLater { start state S { entry { var c: tCfg; c = BaseDeny(RcBaseLater, 2, 1); new World(c); } } }
test tcReachBaseLater [main=TestReachBaseLater]: { TestReachBaseLater, World };
machine TestReachBaseReached { start state S { entry { var c: tCfg; c = BaseDeny(RcBaseReached, 2, 1); c.reads = true; new World(c); } } }
test tcReachBaseReached [main=TestReachBaseReached]: { TestReachBaseReached, World };
machine TestReachBaseOther { start state S { entry { var c: tCfg; c = BaseDeny(RcBaseOther, 2, 1); c.reads = true; new World(c); } } }
test tcReachBaseOther [main=TestReachBaseOther]: { TestReachBaseOther, World };

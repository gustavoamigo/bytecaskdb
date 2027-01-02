// SPDX-License-Identifier: MIT
// wait() for a position that a failover may have abandoned, at both levels of Ack. The
// position is that of a snapshot from db(). Ack::Caller differs from Ack::Majority only in
// when it returns Reached, and what it says then is no promise: tcWaitOnHeld.

fun Waits(v: tVariant, terms: int, writes: int, asks: int): tCfg {
  var c: tCfg;
  c = Cfg(terms, writes);
  c.variant = v; c.fold = v == Reference;
  c.base = true; c.reads = true; c.waits = true; c.asks = asks;
  return c;
}

fun WaitsIdle(v: tVariant): tCfg {
  var c: tCfg;
  c = Waits(v, 2, 1, 0);
  c.idle = true;
  return c;
}

fun WaitsDeny(r: tReach, asks: int): tCfg {
  var c: tCfg;
  c = Waits(Reference, 3, 1, asks);
  c.deny = r; c.fold = false; c.script = MarkerAbove();
  return c;
}

// Node 0 has write 1 alone, and leads term 2 as well. The snapshot is from there: its marker is
// above all that the others show, and that a leader without the write begins with.
fun MarkerAbove(): seq[tStep] {
  var s: seq[tStep];
  s = Written();
  s = Then(s, kRaise, 0, 0); s = Then(s, kPromise, 0, 0); s = Then(s, kPromise, 1, 0);
  s = Then(s, kName, 0, 0); s = Then(s, kPromote, 0, 2);
  s = Then(s, kTake, 0, 0);
  return s;
}

// Node 1 leads term 2 with a write that nobody else has. The marker of the snapshot is where the
// next leader's is, and the snapshot goes on after it.
fun MarkerWithin(): seq[tStep] {
  return Then(Then(LedInTermTwo(), kWrite, 1, 0), kTake, 1, 0);
}

// The leader has been asked by node 1, and has taken its position.
fun AskedBefore(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kAsk, 1, 0); s = Then(s, kQuestionArrives, 1, 0);
  return s;
}

machine TestWait { start state S { entry { new World(Waits(Reference, 2, 2, 0)); } } }
test tcWait [main=TestWait]: { TestWait, World };
machine TestWaitAsks { start state S { entry { var c: tCfg; c = Waits(Reference, 2, 1, 1); c.script = WrittenAndTaken(); new World(c); } } }
test tcWaitAsks [main=TestWaitAsks]: { TestWaitAsks, World };
machine TestWaitThreeTerms { start state S { entry { var c: tCfg; c = Waits(Reference, 3, 1, 1); c.script = MarkerAbove(); new World(c); } } }
test tcWaitThreeTerms [main=TestWaitThreeTerms]: { TestWaitThreeTerms, World };
machine TestWaitIdle { start state S { entry { new World(WaitsIdle(Reference)); } } }
test tcWaitIdle [main=TestWaitIdle]: { TestWaitIdle, World };
machine TestWaitIdleThreeTerms { start state S { entry { var c: tCfg; c = Waits(Reference, 3, 1, 0); c.idle = true; c.script = MarkerAbove(); new World(c); } } }
test tcWaitIdleThreeTerms [main=TestWaitIdleThreeTerms]: { TestWaitIdleThreeTerms, World };

machine TestWaitIdleRestart { start state S { entry { var c: tCfg; c = WaitsIdle(Reference); c.restarts = 1; new World(c); } } }
test tcWaitIdleRestart [main=TestWaitIdleRestart]: { TestWaitIdleRestart, World };

machine TestWaitLoss { start state S { entry { var c: tCfg; c = Waits(Reference, 2, 1, 0); c.losses = 1; new World(c); } } }
test tcWaitLoss [main=TestWaitLoss]: { TestWaitLoss, World };
machine TestWaitMembers { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 1, 2, 1); c.unsure = true; c.reads = true; c.base = true; c.waits = true; new World(c); } } }
test tcWaitMembers [main=TestWaitMembers]: { TestWaitMembers, World };
machine TestWaitOnlyAtEnd { start state S { entry { var c: tCfg; c = Waits(WaitOnlyAtEnd, 3, 1, 0); c.idle = true; c.script = MarkerWithin(); new World(c); } } }
test tcWaitOnlyAtEnd [main=TestWaitOnlyAtEnd]: { TestWaitOnlyAtEnd, World };
machine TestWaitNeverAsks { start state S { entry { var c: tCfg; c = Waits(WaitNeverAsks, 3, 1, 0); c.idle = true; c.script = MarkerAbove(); new World(c); } } }
test tcWaitNeverAsks [main=TestWaitNeverAsks]: { TestWaitNeverAsks, World };
machine TestWaitOnRunningAsk { start state S { entry { var c: tCfg; c = Waits(WaitOnRunningAsk, 2, 1, 1); c.script = AskedBefore(); new World(c); } } }
test tcWaitOnRunningAsk [main=TestWaitOnRunningAsk]: { TestWaitOnRunningAsk, World };
machine TestWaitOtherOnHeld { start state S { entry { new World(Waits(WaitOtherOnHeld, 2, 2, 0)); } } }
test tcWaitOtherOnHeld [main=TestWaitOtherOnHeld]: { TestWaitOtherOnHeld, World };

machine TestReachWaitBelow { start state S { entry { var c: tCfg; c = WaitsDeny(RcWaitBelow, 0); c.script = MarkerWithin(); new World(c); } } }
test tcReachWaitBelow [main=TestReachWaitBelow]: { TestReachWaitBelow, World };
machine TestReachWaitAsked { start state S { entry { new World(WaitsDeny(RcWaitAsked, 1)); } } }
test tcReachWaitAsked [main=TestReachWaitAsked]: { TestReachWaitAsked, World };

// SPDX-License-Identifier: MIT
// > [cluster] *Choosing a leader and externalized liveness*: "Graceful handover (hand_over)."
// In the rows with c.hands the leader's steps are taken
// one by one, and everything else goes on in between. In those with c.hand the failures end
// in some state, and the leader hands over from there. With three nodes the leader and the
// chosen one are a majority, so the rule that all of the log is committed needs four or five.

fun HandCfg(hands: int, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Cfg(terms, writes);
  c.hands = hands;
  return c;
}

fun HandVar(v: tVariant, hands: int, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Var(v, terms, writes);
  c.hands = hands;
  return c;
}

fun HandDeny(r: tReach, hands: int, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Deny(r, terms, writes);
  c.hands = hands;
  return c;
}

// Node 1 has the write, the other three have not, and node 0 hands over to node 1.
fun WrittenToTheChosen(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kWrite, 0, 0); s = Then(s, kPull, 1, 0); s = Then(s, kHearPull, 1, 1);
  s = Then(s, kHandBegin, 1, 0);
  return s;
}

// The text.
machine TestHandover { start state S { entry { var c: tCfg; c = Cfg(3, 1); c.hand = true; new World(c); } } }
test tcHandover [main=TestHandover]: { TestHandover, World };
machine TestHandoverOfFive { start state S { entry { var c: tCfg; c = FiveNodes(Reference, 2, 1, default(seq[tStep])); c.hand = true; new World(c); } } }
test tcHandoverOfFive [main=TestHandoverOfFive]: { TestHandoverOfFive, World };
machine TestHandoverSteps { start state S { entry { var c: tCfg; c = HandCfg(1, 3, 2); new World(c); } } }
test tcHandoverSteps [main=TestHandoverSteps]: { TestHandoverSteps, World };
machine TestHandoverNotYet { start state S { entry { var c: tCfg; c = HandCfg(2, 3, 1); new World(c); } } }
test tcHandoverNotYet [main=TestHandoverNotYet]: { TestHandoverNotYet, World };
machine TestHandoverRestart { start state S { entry { var c: tCfg; c = HandCfg(1, 3, 1); c.restarts = 1; new World(c); } } }
test tcHandoverRestart [main=TestHandoverRestart]: { TestHandoverRestart, World };
machine TestHandoverLoss { start state S { entry { var c: tCfg; c = HandCfg(1, 2, 1); c.losses = 1; new World(c); } } }
test tcHandoverLoss [main=TestHandoverLoss]: { TestHandoverLoss, World };
machine TestHandoverFails { start state S { entry { var c: tCfg; c = HandCfg(1, 3, 1); c.fails = 1; c.late = true; new World(c); } } }
test tcHandoverFails [main=TestHandoverFails]: { TestHandoverFails, World };
machine TestHandoverMembers { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 1); c.unsure = true; c.hands = 1; new World(c); } } }
test tcHandoverMembers [main=TestHandoverMembers]: { TestHandoverMembers, World };
machine TestHandoverMembersLeaving { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 1); c.unsure = true; c.hands = 1; new World(c); } } }
test tcHandoverMembersLeaving [main=TestHandoverMembersLeaving]: { TestHandoverMembersLeaving, World };
machine TestHandoverPlan { start state S { entry { var c: tCfg; c = HandCfg(1, 2, 1); c.base = true; new World(c); } } }
test tcHandoverPlan [main=TestHandoverPlan]: { TestHandoverPlan, World };
machine TestHandoverProceeds { start state S { entry { var c: tCfg; c = HandCfg(1, 2, 1); c.restarts = 1; c.goesOn = true; c.quits = true; new World(c); } } }
test tcHandoverProceeds [main=TestHandoverProceeds]: { TestHandoverProceeds, World };
machine TestHandoverProceedsLeaving { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 1); c.unsure = true; c.hands = 1; c.goesOn = true; c.quits = true; new World(c); } } }
test tcHandoverProceedsLeaving [main=TestHandoverProceedsLeaving]: { TestHandoverProceedsLeaving, World };
machine TestHandoverStepsOfFive { start state S { entry { var c: tCfg; c = FiveNodes(Reference, 2, 1, default(seq[tStep])); c.fold = true; c.hands = 1; new World(c); } } }
test tcHandoverStepsOfFive [main=TestHandoverStepsOfFive]: { TestHandoverStepsOfFive, World };

// Without a rule.
machine TestHandoverEarly { start state S { entry { var c: tCfg; c = Var(HandoverEarly, 2, 1); c.hand = true; new World(c); } } }
test tcHandoverEarly [main=TestHandoverEarly]: { TestHandoverEarly, World };
machine TestHandoverEarlySteps { start state S { entry { var c: tCfg; c = HandVar(HandoverEarly, 1, 2, 1); new World(c); } } }
test tcHandoverEarlySteps [main=TestHandoverEarlySteps]: { TestHandoverEarlySteps, World };
machine TestHandoverUncommitted { start state S { entry { var c: tCfg; c = FiveNodes(HandoverUncommitted, 1, 1, default(seq[tStep])); c.hand = true; new World(c); } } }
test tcHandoverUncommitted [main=TestHandoverUncommitted]: { TestHandoverUncommitted, World };
machine TestHandoverUncommittedSteps { start state S { entry { var c: tCfg; c = FiveNodes(HandoverUncommitted, 2, 1, WrittenToTheChosen()); c.hands = 1; new World(c); } } }
test tcHandoverUncommittedSteps [main=TestHandoverUncommittedSteps]: { TestHandoverUncommittedSteps, World };
machine TestHandoverTakesPlans { start state S { entry { var c: tCfg; c = HandVar(HandoverTakesPlans, 1, 2, 1); new World(c); } } }
test tcHandoverTakesPlans [main=TestHandoverTakesPlans]: { TestHandoverTakesPlans, World };
machine TestHandoverTakenLate { start state S { entry { var c: tCfg; c = HandVar(HandoverTakenLate, 1, 2, 0); c.base = true; new World(c); } } }
test tcHandoverTakenLate [main=TestHandoverTakenLate]: { TestHandoverTakenLate, World };
machine TestHandoverToRemoved { start state S { entry { var c: tCfg; c = ListVar(HandoverToRemoved, 3, 2, 1, 2, 0); c.unsure = true; c.hands = 1; c.goesOn = true; c.quits = true; new World(c); } } }
test tcHandoverToRemoved [main=TestHandoverToRemoved]: { TestHandoverToRemoved, World };
machine TestHandoverLeadsAgain { start state S { entry { var c: tCfg; c = HandVar(HandoverLeadsAgain, 1, 2, 0); c.quits = true; new World(c); } } }
test tcHandoverLeadsAgain [main=TestHandoverLeadsAgain]: { TestHandoverLeadsAgain, World };

// The situations that matter are reached.
machine TestReachHandedOver { start state S { entry { var c: tCfg; c = HandDeny(RcHandedOver, 1, 2, 1); new World(c); } } }
test tcReachHandedOver [main=TestReachHandedOver]: { TestReachHandedOver, World };
machine TestReachHandedToAnother { start state S { entry { var c: tCfg; c = HandDeny(RcHandedToAnother, 1, 2, 1); new World(c); } } }
test tcReachHandedToAnother [main=TestReachHandedToAnother]: { TestReachHandedToAnother, World };
machine TestReachHandedLater { start state S { entry { var c: tCfg; c = HandDeny(RcHandedLater, 2, 2, 1); new World(c); } } }
test tcReachHandedLater [main=TestReachHandedLater]: { TestReachHandedLater, World };
machine TestReachHandedAway { start state S { entry { var c: tCfg; c = ListDeny(RcHandedAway, 4, 4, 1, 2, 1); c.unsure = true; c.hands = 1; new World(c); } } }
test tcReachHandedAway [main=TestReachHandedAway]: { TestReachHandedAway, World };
machine TestReachTakenBefore { start state S { entry { var c: tCfg; c = HandDeny(RcTakenBefore, 1, 2, 0); c.base = true; new World(c); } } }
test tcReachTakenBefore [main=TestReachTakenBefore]: { TestReachTakenBefore, World };
machine TestReachTakenAfter { start state S { entry { var c: tCfg; c = HandDeny(RcTakenAfter, 1, 2, 1); new World(c); } } }
test tcReachTakenAfter [main=TestReachTakenAfter]: { TestReachTakenAfter, World };

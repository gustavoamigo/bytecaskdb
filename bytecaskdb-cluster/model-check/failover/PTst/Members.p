// SPDX-License-Identifier: MIT
// Changing the list of members: *Adding and removing members*, and what *Vacuum under
// failover* and *If the record or a majority of the disks is lost* say of it. Four nodes, or
// three where the list shrinks and grows again. Two majorities without a node in common need two
// changes, a commit and an election, so most rows start after a given run-up, as in FiveNodes.p.

// `members` of the `nodes` are in the list, and it changes at most `changes` times.
fun ListCfg(nodes: int, members: int, changes: int, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = Cfg(terms, writes);
  c.nodes = nodes; c.members = members; c.changes = changes;
  return c;
}

fun ListVar(v: tVariant, nodes: int, members: int, changes: int, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = ListCfg(nodes, members, changes, terms, writes);
  c.variant = v; c.fold = false;
  return c;
}

fun ListDeny(r: tReach, nodes: int, members: int, changes: int, terms: int, writes: int): tCfg {
  var c: tCfg;
  c = ListCfg(nodes, members, changes, terms, writes);
  c.deny = r; c.fold = false;
  return c;
}

// Node 3 is being added by node 0, has its copy and has reported it.
fun Joined(s: seq[tStep]): seq[tStep] {
  s = Then(s, kAdd, 3, 0);
  s = Copied(s, 3, 0);
  s = Then(s, kHearPull, 3, 1);
  return s;
}

// Then write 1 is on nodes 0 and 1, and acknowledged. Neither node 2 nor node 3 has it.
fun JoinedAndWritten(): seq[tStep] {
  var s: seq[tStep];
  s = Joined(s);
  s = Then(s, kWrite, 0, 0); s = Then(s, kPull, 1, 0); s = Then(s, kHearPull, 1, 1);
  return s;
}

// Then node 3 is a member. Three of four are a majority, and two have the write.
fun AddedAfterTheWrite(): seq[tStep] { return Then(JoinedAndWritten(), kChange, 0, 3); }

// The same, and node 0 does not know it yet.
fun AddedUnknown(): seq[tStep] {
  var s: seq[tStep];
  s = Then(JoinedAndWritten(), kChangeSent, 0, 3); s = Then(s, kChangeLands, 3, 0);
  return s;
}

// The same, and node 1 leads term 2, chosen by nodes 1, 2 and 3.
fun AddedAndReplaced(): seq[tStep] {
  var s: seq[tStep];
  s = Then(AddedUnknown(), kRaise, 0, 0);
  s = ThreePromise(s, 1, 2, 3);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 2);
  return s;
}

// Node 0 is adding node 3, which has not completed its copy, and restarts.
fun CopyingFromTheRestarted(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kAdd, 3, 0); s = Then(s, kCopy, 3, 0); s = Then(s, kRestart, 0, 0);
  return s;
}

// Then it leads term 2, and vacuums to what the members have reported there: its marker.
fun CopyFromBefore(): seq[tStep] {
  var s: seq[tStep];
  s = Then(CopyingFromTheRestarted(), kRaise, 0, 0);
  s = Then(s, kPromise, 0, 0); s = Then(s, kPromise, 1, 0);
  s = Then(s, kName, 0, 0); s = Then(s, kPromote, 0, 2);
  s = Then(s, kPull, 1, 0); s = Then(s, kHearPull, 1, 2);
  s = Then(s, kAdopt, 2, 2); s = Then(s, kPull, 2, 0); s = Then(s, kHearPull, 2, 2);
  s = Then(s, kVacuum, 0, 0);
  return s;
}

// The same in one term: the addition is ended, and node 0 vacuums past a write.
fun CopyFromBeforeTheEnd(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kAdd, 3, 0); s = Then(s, kCopy, 3, 0); s = Then(s, kForget, 3, 0);
  s = Then(s, kWrite, 0, 0);
  s = Then(s, kPull, 1, 0); s = Then(s, kHearPull, 1, 1);
  s = Then(s, kPull, 2, 0); s = Then(s, kHearPull, 2, 1);
  s = Then(s, kVacuum, 0, 0);
  return s;
}

// Node 3 has its copy, and the swap that adds it is open.
fun JoinedAndSent(): seq[tStep] { return Then(Joined(default(seq[tStep])), kChangeSent, 0, 3); }

// Node 2 is removed, and node 0 does not know it yet. Its commit is on nodes 0 and 2.
fun RemovedAndStillCounted(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kChangeSent, 0, 2); s = Then(s, kChangeLands, 2, 0);
  s = Then(s, kWrite, 0, 0); s = Then(s, kPull, 2, 0); s = Then(s, kHearPull, 2, 1);
  return s;
}

// What the operator does before a run-up in which node 3 is added.
fun CalledFor(n: int, s: seq[tStep]): seq[tStep] {
  var r: seq[tStep]; var k: tStep;
  r = Then(r, kCall, n, 0);
  foreach (k in s) { r = Then(r, k.what, k.node, k.arg); }
  return r;
}

// Node 1 leads term 2, and write 1 is acknowledged there. Node 0 leads term 1 in its own
// mind, and is adding node 3.
fun JoiningAnOldLeader(): seq[tStep] {
  var s: seq[tStep];
  s = Then(s, kAdd, 3, 0);
  s = Then(s, kRaise, 0, 0);
  s = Then(s, kPromise, 1, 0); s = Then(s, kPromise, 2, 0);
  s = Then(s, kName, 1, 0); s = Then(s, kPromote, 1, 2);
  s = Then(s, kWrite, 1, 0); s = Then(s, kPull, 2, 1); s = Then(s, kHearPull, 2, 2);
  return s;
}

// Node 0 led term 1 and has writes that nobody else has. Node 1 leads term 2 with node 2.
fun OldLeadersTail(writes: int): seq[tStep] {
  var s: seq[tStep];
  s = NamedInTermTwo(writes);
  s = Then(s, kPromote, 1, 2);
  s = Then(s, kPull, 2, 1); s = Then(s, kHearPull, 2, 2);
  return s;
}

// The same, and node 0 had removed node 3 before that.
fun RemovedAndOldLeadersTail(writes: int): seq[tStep] {
  var s: seq[tStep]; var k: tStep;
  s = Then(s, kChange, 0, 3);
  foreach (k in OldLeadersTail(writes)) { s = Then(s, k.what, k.node, k.arg); }
  return s;
}

// The text: nothing acknowledged is lost, and nothing shown.
machine TestMembersTwoChanges { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 2, 2, 1); c.unsure = true; new World(c); } } }
test tcMembersTwoChanges [main=TestMembersTwoChanges]: { TestMembersTwoChanges, World };
machine TestMembersRemoved { start state S { entry { var c: tCfg; c = ListCfg(4, 4, 2, 2, 1); c.unsure = true; c.running = true; new World(c); } } }
test tcMembersRemoved [main=TestMembersRemoved]: { TestMembersRemoved, World };
machine TestMembersOfTwo { start state S { entry { var c: tCfg; c = ListCfg(4, 2, 2, 2, 1); c.unsure = true; new World(c); } } }
test tcMembersOfTwo [main=TestMembersOfTwo]: { TestMembersOfTwo, World };
machine TestMembersThree { start state S { entry { var c: tCfg; c = ListCfg(3, 2, 2, 3, 1); c.unsure = true; new World(c); } } }
test tcMembersThree [main=TestMembersThree]: { TestMembersThree, World };
machine TestMembersTwoWrites { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 2); c.unsure = true; c.lost = true; new World(c); } } }
test tcMembersTwoWrites [main=TestMembersTwoWrites]: { TestMembersTwoWrites, World };
machine TestMembersAdded { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 3, 1); c.script = JoinedAndWritten(); new World(c); } } }
test tcMembersAdded [main=TestMembersAdded]: { TestMembersAdded, World };
machine TestMembersReplaced { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 2, 3, 2); c.unsure = true; c.script = AddedAndReplaced(); new World(c); } } }
test tcMembersReplaced [main=TestMembersReplaced]: { TestMembersReplaced, World };
machine TestMembersFourTerms { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 2, 4, 1); c.unsure = true; c.script = AddedAndReplaced(); new World(c); } } }
test tcMembersFourTerms [main=TestMembersFourTerms]: { TestMembersFourTerms, World };
machine TestMembersRestart { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 1); c.unsure = true; c.restarts = 1; new World(c); } } }
test tcMembersRestart [main=TestMembersRestart]: { TestMembersRestart, World };
machine TestMembersLoss { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 1); c.losses = 1; new World(c); } } }
test tcMembersLoss [main=TestMembersLoss]: { TestMembersLoss, World };
machine TestMembersLossAgain { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 1); c.losses = 1; c.running = true; new World(c); } } }
test tcMembersLossAgain [main=TestMembersLossAgain]: { TestMembersLossAgain, World };
machine TestMembersReads { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 1); c.reads = true; c.restarts = 1; c.running = true; new World(c); } } }
test tcMembersReads [main=TestMembersReads]: { TestMembersReads, World };
machine TestMembersReadsJoining { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 1); c.reads = true; c.was = true; new World(c); } } }
test tcMembersReadsJoining [main=TestMembersReadsJoining]: { TestMembersReadsJoining, World };
machine TestMembersCatchUp { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 1, 2, 1); c.reads = true; c.asks = 1; c.unsure = true; new World(c); } } }
test tcMembersCatchUp [main=TestMembersCatchUp]: { TestMembersCatchUp, World };
machine TestMembersCatchUpJoined { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 1); c.reads = true; c.asks = 1; c.unsure = true; c.script = JoiningAnOldLeader(); new World(c); } } }
test tcMembersCatchUpJoined [main=TestMembersCatchUpJoined]: { TestMembersCatchUpJoined, World };
machine TestMembersRefusal { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 1, 2, 1); c.asks = 1; c.refusals = true; c.unsure = true; new World(c); } } }
test tcMembersRefusal [main=TestMembersRefusal]: { TestMembersRefusal, World };
machine TestMembersUnknown { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 1, 2, 0); c.reads = true; c.asks = 1; c.request = true; c.script = Requested(); new World(c); } } }
test tcMembersUnknown [main=TestMembersUnknown]: { TestMembersUnknown, World };

// The text: vacuum.
machine TestMembersVacuum { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 0); c.was = true; c.vacuums = 1; new World(c); } } }
test tcMembersVacuum [main=TestMembersVacuum]: { TestMembersVacuum, World };
machine TestMembersVacuumRestart { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 1, 1); c.was = true; c.vacuums = 1; c.restarts = 1; c.unsure = true; new World(c); } } }
test tcMembersVacuumRestart [main=TestMembersVacuumRestart]: { TestMembersVacuumRestart, World };
machine TestMembersVacuumAgain { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 1); c.vacuums = 1; c.running = true; new World(c); } } }
test tcMembersVacuumAgain [main=TestMembersVacuumAgain]: { TestMembersVacuumAgain, World };

// The text: an answer of the record that is late, a copy from before, and an addition that is ended.
machine TestMembersSlow { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 2, 2, 1); c.slow = 1; c.unsure = true; c.script = Joined(default(seq[tStep])); new World(c); } } }
test tcMembersSlow [main=TestMembersSlow]: { TestMembersSlow, World };
machine TestMembersSlowOfThree { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 1); c.slow = 1; c.unsure = true; new World(c); } } }
test tcMembersSlowOfThree [main=TestMembersSlowOfThree]: { TestMembersSlowOfThree, World };
machine TestMembersCopyFromBefore { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 0); c.vacuums = 1; c.restarts = 1; c.script = CopyingFromTheRestarted(); new World(c); } } }
test tcMembersCopyFromBefore [main=TestMembersCopyFromBefore]: { TestMembersCopyFromBefore, World };
machine TestMembersEnded { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 1, 1); c.vacuums = 1; c.unsure = true; c.forgets = 1; new World(c); } } }
test tcMembersEnded [main=TestMembersEnded]: { TestMembersEnded, World };
machine TestMembersEndedTwoTerms { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 0); c.vacuums = 1; c.forgets = 1; c.script = Joined(default(seq[tStep])); new World(c); } } }
test tcMembersEndedTwoTerms [main=TestMembersEndedTwoTerms]: { TestMembersEndedTwoTerms, World };

// The text: a majority of the members that is up goes on.
machine TestMembersProceed { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 1); c.unsure = true; c.goesOn = true; new World(c); } } }
test tcMembersProceed [main=TestMembersProceed]: { TestMembersProceed, World };
machine TestMembersProceedFewer { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 3, 2, 1); c.unsure = true; c.goesOn = true; c.restarts = 1; new World(c); } } }
test tcMembersProceedFewer [main=TestMembersProceedFewer]: { TestMembersProceedFewer, World };
machine TestMembersIdle { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 1); c.unsure = true; c.reads = true; c.idle = true; new World(c); } } }
test tcMembersIdle [main=TestMembersIdle]: { TestMembersIdle, World };
machine TestMembersBoundIdle { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 0); c.reads = true; c.idle = true; c.vacuums = 1; new World(c); } } }
test tcMembersBoundIdle [main=TestMembersBoundIdle]: { TestMembersBoundIdle, World };
machine TestMembersGone { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 3, 2, 1); c.gone = true; c.unsure = true; new World(c); } } }
test tcMembersGone [main=TestMembersGone]: { TestMembersGone, World };
machine TestMembersGoneOfFour { start state S { entry { var c: tCfg; c = ListCfg(4, 4, 1, 1, 2); c.gone = true; new World(c); } } }
test tcMembersGoneOfFour [main=TestMembersGoneOfFour]: { TestMembersGoneOfFour, World };

// The text: the record is lost.
machine TestMembersLostRecord { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 1); c.unsure = true; c.lost = true; new World(c); } } }
test tcMembersLostRecord [main=TestMembersLostRecord]: { TestMembersLostRecord, World };
machine TestMembersLostTail { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 4); c.unsure = true; c.lost = true; c.script = OldLeadersTail(2); new World(c); } } }
test tcMembersLostTail [main=TestMembersLostTail]: { TestMembersLostTail, World };
machine TestMembersLostTailOfThree { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 4); c.unsure = true; c.lost = true; c.script = OldLeadersTail(3); new World(c); } } }
test tcMembersLostTailOfThree [main=TestMembersLostTailOfThree]: { TestMembersLostTailOfThree, World };

// The text: the operator goes by what his calls answered, or starts failover again.
machine TestMembersTold { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 2, 2, 1); c.unsure = true; c.told = true; c.lost = true; new World(c); } } }
test tcMembersTold [main=TestMembersTold]: { TestMembersTold, World };
machine TestMembersToldTail { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 2, 2, 3); c.unsure = true; c.told = true; c.lost = true; c.script = OldLeadersTail(2); new World(c); } } }
test tcMembersToldTail [main=TestMembersToldTail]: { TestMembersToldTail, World };
machine TestMembersAgain { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 1, 2, 2); c.unsure = true; c.losses = 1; c.again = true; c.script = RemovedAndStillCounted(); new World(c); } } }
test tcMembersAgain [main=TestMembersAgain]: { TestMembersAgain, World };
machine TestMembersAgainOther { start state S { entry { var c: tCfg; c = ListCfg(4, 3, 1, 2, 2); c.unsure = true; c.again = true; c.other = true; c.script = Then(AddedUnknown(), kStartAgain, 4, 0); new World(c); } } }
test tcMembersAgainOther [main=TestMembersAgainOther]: { TestMembersAgainOther, World };
machine TestMembersAgainOtherOfThree { start state S { entry { var c: tCfg; c = ListCfg(3, 3, 1, 2, 1); c.unsure = true; c.again = true; c.other = true; new World(c); } } }
test tcMembersAgainOtherOfThree [main=TestMembersAgainOtherOfThree]: { TestMembersAgainOtherOfThree, World };

// The text, sampled: everything at once.
machine TestSampledMembers { start state S { entry { var c: tCfg; c = ListCfg(5, 3, 4, 5, 4); c.unsure = true; c.running = true; c.throws = 1; c.slow = 2; c.forgets = 1; c.restarts = 2; c.losses = 1; c.cuts = true; c.late = true; c.reads = true; c.asks = 3; c.refusals = true; c.request = true; c.vacuums = 2; c.fails = 1; c.names = true; c.lands = true; new World(c); } } }
test tcSampledMembers [main=TestSampledMembers]: { TestSampledMembers, World };
machine TestSampledListProceeds { start state S { entry { var c: tCfg; c = ListCfg(5, 2, 5, 4, 3); c.unsure = true; c.running = true; c.throws = 1; c.forgets = 1; c.again = true; c.other = true; c.restarts = 2; c.losses = 1; c.cuts = true; c.goesOn = true; c.gone = true; c.lost = true; c.fails = 1; c.names = true; c.lands = true; new World(c); } } }
test tcSampledListProceeds [main=TestSampledListProceeds]: { TestSampledListProceeds, World };

// Without a rule.
machine TestChangeBeforeMarker { start state S { entry { var c: tCfg; c = ListVar(ChangeBeforeMarker, 4, 3, 2, 3, 1); c.unsure = true; c.script = AddedAndReplaced(); new World(c); } } }
test tcChangeBeforeMarker [main=TestChangeBeforeMarker]: { TestChangeBeforeMarker, World };
machine TestChangeBeforeAcked { start state S { entry { var c: tCfg; c = ListVar(ChangeBeforeAcked, 4, 3, 2, 2, 1); c.script = AddedAfterTheWrite(); new World(c); } } }
test tcChangeBeforeAcked [main=TestChangeBeforeAcked]: { TestChangeBeforeAcked, World };
machine TestCommittedGoesBack { start state S { entry { var c: tCfg; c = ListVar(CommittedGoesBack, 4, 3, 2, 2, 1); c.script = AddedAfterTheWrite(); new World(c); } } }
test tcCommittedGoesBack [main=TestCommittedGoesBack]: { TestCommittedGoesBack, World };
machine TestChangeUnfenced { start state S { entry { var c: tCfg; c = ListVar(ChangeUnfenced, 4, 3, 2, 2, 1); c.unsure = true; c.script = Then(JoinedAndWritten(), kChangeSent, 0, 3); new World(c); } } }
test tcChangeUnfenced [main=TestChangeUnfenced]: { TestChangeUnfenced, World };
machine TestTwoAtOnce { start state S { entry { var c: tCfg; c = ListVar(TwoAtOnce, 4, 3, 2, 2, 1); c.script = JoinedAndWritten(); new World(c); } } }
test tcTwoAtOnce [main=TestTwoAtOnce]: { TestTwoAtOnce, World };
machine TestLeaderRemovesItself { start state S { entry { var c: tCfg; c = ListVar(LeaderRemovesItself, 4, 4, 1, 2, 1); new World(c); } } }
test tcLeaderRemovesItself [main=TestLeaderRemovesItself]: { TestLeaderRemovesItself, World };
machine TestOldListForEver { start state S { entry { var c: tCfg; c = ListVar(OldListForEver, 4, 3, 2, 2, 1); c.script = JoinedAndWritten(); new World(c); } } }
test tcOldListForEver [main=TestOldListForEver]: { TestOldListForEver, World };
machine TestReadsOnce { start state S { entry { var c: tCfg; c = ListVar(ReadsOnce, 4, 4, 1, 2, 1); c.unsure = true; c.goesOn = true; new World(c); } } }
test tcReadsOnce [main=TestReadsOnce]: { TestReadsOnce, World };
machine TestElectOnFirstList { start state S { entry { var c: tCfg; c = ListVar(ElectOnFirstList, 4, 3, 2, 2, 1); c.script = Joined(default(seq[tStep])); new World(c); } } }
test tcElectOnFirstList [main=TestElectOnFirstList]: { TestElectOnFirstList, World };
machine TestRemovedPromises { start state S { entry { var c: tCfg; c = ListVar(OutsidersPromise, 4, 4, 1, 2, 1); new World(c); } } }
test tcRemovedPromises [main=TestRemovedPromises]: { TestRemovedPromises, World };
machine TestJoinerPromises { start state S { entry { var c: tCfg; c = ListVar(OutsidersPromise, 4, 3, 1, 2, 1); c.script = Joined(default(seq[tStep])); new World(c); } } }
test tcJoinerPromises [main=TestJoinerPromises]: { TestJoinerPromises, World };
machine TestJoinerConfirms { start state S { entry { var c: tCfg; c = ListVar(OutsidersConfirm, 4, 3, 1, 2, 1); c.reads = true; c.asks = 1; c.script = JoiningAnOldLeader(); new World(c); } } }
test tcJoinerConfirms [main=TestJoinerConfirms]: { TestJoinerConfirms, World };
machine TestJoinerCounted { start state S { entry { var c: tCfg; c = ListVar(JoinerCounted, 4, 3, 1, 2, 1); c.script = Joined(default(seq[tStep])); new World(c); } } }
test tcJoinerCounted [main=TestJoinerCounted]: { TestJoinerCounted, World };
machine TestRemovedCounted { start state S { entry { var c: tCfg; c = ListVar(RemovedCounted, 4, 4, 1, 2, 1); new World(c); } } }
test tcRemovedCounted [main=TestRemovedCounted]: { TestRemovedCounted, World };
machine TestRemovedServed { start state S { entry { var c: tCfg; c = ListVar(RemovedServed, 3, 3, 1, 1, 1); c.vacuums = 1; new World(c); } } }
test tcRemovedServed [main=TestRemovedServed]: { TestRemovedServed, World };
machine TestJoinerKeepsDirectory { start state S { entry { var c: tCfg; c = ListVar(JoinerKeepsDirectory, 4, 3, 1, 1, 1); c.was = true; c.vacuums = 1; new World(c); } } }
test tcJoinerKeepsDirectory [main=TestJoinerKeepsDirectory]: { TestJoinerKeepsDirectory, World };
machine TestJoinerBelowCopy { start state S { entry { var c: tCfg; c = ListVar(JoinerBelowCopy, 4, 3, 1, 1, 1); c.was = true; c.vacuums = 1; new World(c); } } }
test tcJoinerBelowCopy [main=TestJoinerBelowCopy]: { TestJoinerBelowCopy, World };
machine TestJoinerUnbounded { start state S { entry { var c: tCfg; c = ListVar(JoinerUnbounded, 4, 3, 1, 1, 1); c.vacuums = 1; new World(c); } } }
test tcJoinerUnbounded [main=TestJoinerUnbounded]: { TestJoinerUnbounded, World };
machine TestOldAnswerUsed { start state S { entry { var c: tCfg; c = ListVar(OldAnswerUsed, 4, 3, 2, 2, 1); c.slow = 1; c.script = Joined(default(seq[tStep])); new World(c); } } }
test tcOldAnswerUsed [main=TestOldAnswerUsed]: { TestOldAnswerUsed, World };
machine TestEarlierCopyCounts { start state S { entry { var c: tCfg; c = ListVar(EarlierCopyCounts, 4, 3, 1, 2, 0); c.vacuums = 1; c.restarts = 1; c.script = CopyFromBefore(); new World(c); } } }
test tcEarlierCopyCounts [main=TestEarlierCopyCounts]: { TestEarlierCopyCounts, World };
machine TestEarlierCopyCountsAgain { start state S { entry { var c: tCfg; c = ListVar(EarlierCopyCounts, 4, 3, 1, 1, 1); c.vacuums = 1; c.forgets = 1; c.script = CopyFromBeforeTheEnd(); new World(c); } } }
test tcEarlierCopyCountsAgain [main=TestEarlierCopyCountsAgain]: { TestEarlierCopyCountsAgain, World };
machine TestForgetsAtOnce { start state S { entry { var c: tCfg; c = ListVar(ForgetsAtOnce, 4, 3, 1, 1, 1); c.vacuums = 1; c.unsure = true; c.forgets = 1; c.script = JoinedAndSent(); new World(c); } } }
test tcForgetsAtOnce [main=TestForgetsAtOnce]: { TestForgetsAtOnce, World };
machine TestAddedWithoutData { start state S { entry { var c: tCfg; c = ListVar(AddedWithoutData, 4, 3, 1, 1, 1); c.goesOn = true; new World(c); } } }
test tcAddedWithoutData [main=TestAddedWithoutData]: { TestAddedWithoutData, World };
machine TestWithoutNext { start state S { entry { var c: tCfg; c = ListVar(WithoutNext, 3, 3, 1, 1, 1); c.gone = true; new World(c); } } }
test tcWithoutNext [main=TestWithoutNext]: { TestWithoutNext, World };
machine TestNextAtCall { start state S { entry { var c: tCfg; c = ListVar(NextAtCall, 3, 3, 1, 1, 2); c.gone = true; new World(c); } } }
test tcNextAtCall [main=TestNextAtCall]: { TestNextAtCall, World };

// Without a rule of a lost record.
machine TestLostLastList { start state S { entry { var c: tCfg; c = ListVar(LostLastList, 3, 3, 1, 2, 4); c.lost = true; c.script = OldLeadersTail(3); new World(c); } } }
test tcLostLastList [main=TestLostLastList]: { TestLostLastList, World };
machine TestLostListBefore { start state S { entry { var c: tCfg; c = ListVar(LostListBefore, 4, 4, 1, 2, 4); c.lost = true; c.script = RemovedAndOldLeadersTail(3); new World(c); } } }
test tcLostListBefore [main=TestLostListBefore]: { TestLostListBefore, World };
machine TestLostOlderList { start state S { entry { var c: tCfg; c = ListVar(LostOlderList, 4, 3, 2, 2, 2); c.lost = true; new World(c); } } }
test tcLostOlderList [main=TestLostOlderList]: { TestLostOlderList, World };
machine TestDoneAtOnce { start state S { entry { var c: tCfg; c = ListVar(DoneAtOnce, 4, 3, 2, 2, 1); c.told = true; c.lost = true; c.script = CalledFor(3, JoinedAndWritten()); new World(c); } } }
test tcDoneAtOnce [main=TestDoneAtOnce]: { TestDoneAtOnce, World };
machine TestLostRemovedIgnored { start state S { entry { var c: tCfg; c = ListVar(LostRemovedIgnored, 3, 3, 1, 1, 1); c.unsure = true; c.losses = 1; c.lost = true; c.script = RemovedAndStillCounted(); new World(c); } } }
test tcLostRemovedIgnored [main=TestLostRemovedIgnored]: { TestLostRemovedIgnored, World };
machine TestLostChosenLeftOut { start state S { entry { var c: tCfg; c = ListVar(LostChosenLeftOut, 4, 3, 1, 2, 1); c.again = true; c.other = true; new World(c); } } }
test tcLostChosenLeftOut [main=TestLostChosenLeftOut]: { TestLostChosenLeftOut, World };

// Rules that would do as well.
machine TestChangeByNextList { start state S { entry { var c: tCfg; c = ListVar(ChangeByNextList, 4, 3, 2, 2, 1); new World(c); } } }
test tcChangeByNextList [main=TestChangeByNextList]: { TestChangeByNextList, World };
machine TestChangeByNextListReplaced { start state S { entry { var c: tCfg; c = ListVar(ChangeByNextList, 4, 3, 2, 3, 2); c.unsure = true; c.script = AddedAndReplaced(); new World(c); } } }
test tcChangeByNextListReplaced [main=TestChangeByNextListReplaced]: { TestChangeByNextListReplaced, World };
machine TestChangeByNextListGone { start state S { entry { var c: tCfg; c = ListVar(ChangeByNextList, 3, 3, 3, 2, 1); c.gone = true; new World(c); } } }
test tcChangeByNextListGone [main=TestChangeByNextListGone]: { TestChangeByNextListGone, World };
machine TestLostSettledList { start state S { entry { var c: tCfg; c = ListVar(LostSettledList, 3, 3, 2, 2, 3); c.lost = true; c.unsure = true; c.script = OldLeadersTail(2); new World(c); } } }
test tcLostSettledList [main=TestLostSettledList]: { TestLostSettledList, World };

// The situations that matter are reached.
machine TestReachBehindAck { start state S { entry { var c: tCfg; c = ListDeny(RcBehindAck, 4, 3, 1, 1, 1); c.unsure = true; new World(c); } } }
test tcReachBehindAck [main=TestReachBehindAck]: { TestReachBehindAck, World };
machine TestReachBehindReplaced { start state S { entry { var c: tCfg; c = ListDeny(RcBehindReplaced, 4, 3, 1, 2, 2); c.unsure = true; new World(c); } } }
test tcReachBehindReplaced [main=TestReachBehindReplaced]: { TestReachBehindReplaced, World };
machine TestReachJoinerNeeded { start state S { entry { var c: tCfg; c = ListDeny(RcJoinerNeeded, 4, 3, 1, 2, 1); new World(c); } } }
test tcReachJoinerNeeded [main=TestReachJoinerNeeded]: { TestReachJoinerNeeded, World };
machine TestReachAddedAgain { start state S { entry { var c: tCfg; c = ListDeny(RcAddedAgain, 4, 3, 1, 2, 1); c.was = true; new World(c); } } }
test tcReachAddedAgain [main=TestReachAddedAgain]: { TestReachAddedAgain, World };
machine TestReachBelowCopy { start state S { entry { var c: tCfg; c = ListDeny(RcBelowCopy, 4, 3, 1, 1, 1); c.was = true; new World(c); } } }
test tcReachBelowCopy [main=TestReachBelowCopy]: { TestReachBelowCopy, World };
machine TestReachCommittedWaits { start state S { entry { var c: tCfg; c = ListDeny(RcCommittedWaits, 4, 3, 1, 1, 1); new World(c); } } }
test tcReachCommittedWaits [main=TestReachCommittedWaits]: { TestReachCommittedWaits, World };
machine TestReachAlone { start state S { entry { var c: tCfg; c = ListDeny(RcAlone, 3, 3, 2, 1, 1); new World(c); } } }
test tcReachAlone [main=TestReachAlone]: { TestReachAlone, World };
machine TestReachRestartedJoining { start state S { entry { var c: tCfg; c = ListDeny(RcRestartedJoining, 4, 3, 1, 1, 0); c.restarts = 1; new World(c); } } }
test tcReachRestartedJoining [main=TestReachRestartedJoining]: { TestReachRestartedJoining, World };
machine TestReachOverlappingLists { start state S { entry { var c: tCfg; c = ListDeny(RcOverlappingLists, 4, 3, 1, 2, 1); new World(c); } } }
test tcReachOverlappingLists [main=TestReachOverlappingLists]: { TestReachOverlappingLists, World };
machine TestReachListLostOneGone { start state S { entry { var c: tCfg; c = ListDeny(RcLostOneGone, 4, 3, 1, 2, 1); c.lost = true; new World(c); } } }
test tcReachListLostOneGone [main=TestReachListLostOneGone]: { TestReachListLostOneGone, World };
machine TestReachOldAnswer { start state S { entry { var c: tCfg; c = ListDeny(RcOldAnswer, 4, 3, 1, 1, 1); c.slow = 1; c.unsure = true; new World(c); } } }
test tcReachOldAnswer [main=TestReachOldAnswer]: { TestReachOldAnswer, World };
machine TestReachEarlierCopy { start state S { entry { var c: tCfg; c = ListDeny(RcEarlierCopy, 4, 3, 1, 1, 0); c.forgets = 1; new World(c); } } }
test tcReachEarlierCopy [main=TestReachEarlierCopy]: { TestReachEarlierCopy, World };
machine TestReachUndone { start state S { entry { var c: tCfg; c = ListDeny(RcUndone, 4, 3, 2, 1, 0); c.told = true; c.unsure = true; new World(c); } } }
test tcReachUndone [main=TestReachUndone]: { TestReachUndone, World };
machine TestReachUndoneRemoval { start state S { entry { var c: tCfg; c = ListDeny(RcUndoneRemoval, 3, 3, 2, 1, 0); c.told = true; c.unsure = true; new World(c); } } }
test tcReachUndoneRemoval [main=TestReachUndoneRemoval]: { TestReachUndoneRemoval, World };
machine TestReachAddedRunning { start state S { entry { var c: tCfg; c = ListDeny(RcAddedRunning, 3, 3, 2, 1, 0); c.running = true; new World(c); } } }
test tcReachAddedRunning [main=TestReachAddedRunning]: { TestReachAddedRunning, World };
machine TestReachRemovedChosen { start state S { entry { var c: tCfg; c = ListDeny(RcRemovedChosen, 3, 3, 1, 1, 1); c.unsure = true; c.losses = 1; c.again = true; c.script = RemovedAndStillCounted(); new World(c); } } }
test tcReachRemovedChosen [main=TestReachRemovedChosen]: { TestReachRemovedChosen, World };

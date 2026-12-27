// SPDX-License-Identifier: MIT
// One machine and one test for each row of checks.txt, in its order.

// Choosing (PSrc/Trying.p): three nodes, leader_timeout of 4 ticks, a step within one, and
// a leader that is heard every 3. slow: how long a named node takes to be ready.
fun Setup(rule: tRule, slow: int, crashes: int, restarts: int): tSetup {
  var c: tSetup;
  c.rule = rule; c.nodes = 3; c.timeout = 4; c.prompt = 1; c.gap = 3; c.slow = slow; c.most = 7;
  c.crashes = crashes; c.restarts = restarts; c.calm = 6; c.fold = rule == AsWritten;
  return c;
}

// The pull loop (PSrc/Hearing.p): leader_timeout of 16 ticks. A pull is given up after half
// of it, and one that was refused is made again after a quarter.
fun Pulls(rule: tPullRule, delay: int): tPulls {
  var c: tPulls;
  c.rule = rule; c.timeout = 16; c.delay = delay; c.call = 8; c.again = 4; c.ready = true; c.ticks = 40;
  return c;
}

// The text as it is meant, above: each must hold.
machine TestStops { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); new Trying(c); } } }
test tcStops [main=TestStops]: { TestStops, Trying };
machine TestSlow { start state S { entry { var c: tSetup; c = Setup(AsWritten, 14, 1, 0); new Trying(c); } } }
test tcSlow [main=TestSlow]: { TestSlow, Trying };
machine TestComesBack { start state S { entry { var c: tSetup; c = Setup(AsWritten, 4, 1, 1); c.timeout = 3; c.gap = 2; c.calm = 4; new Trying(c); } } }
test tcComesBack [main=TestComesBack]: { TestComesBack, Trying };
machine TestChoosersStop { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 2, 1); c.timeout = 3; c.gap = 2; c.calm = 4; new Trying(c); } } }
test tcChoosersStop [main=TestChoosersStop]: { TestChoosersStop, Trying };
machine TestMajorityDown { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 2, 1); c.outage = 4; c.timeout = 3; c.gap = 2; c.calm = 4; new Trying(c); } } }
test tcMajorityDown [main=TestMajorityDown]: { TestMajorityDown, Trying };
machine TestRestarts { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.bounces = 2; new Trying(c); } } }
test tcRestarts [main=TestRestarts]: { TestRestarts, Trying };
machine TestDeaf { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.cut[0] = 2; c.calm = 20; new Trying(c); } } }
test tcDeaf [main=TestDeaf]: { TestDeaf, Trying };
machine TestDeafFive { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.nodes = 5; c.cut[3] = 0; c.cut[4] = 0; c.calm = 10; new Trying(c); } } }
test tcDeafFive [main=TestDeafFive]: { TestDeafFive, Trying };
machine TestDeafStops { start state S { entry { var c: tSetup; c = Setup(AsWritten, 4, 1, 1); c.cut[0] = 2; c.timeout = 3; c.gap = 2; c.calm = 4; new Trying(c); } } }
test tcDeafStops [main=TestDeafStops]: { TestDeafStops, Trying };
machine TestMissing { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.nodes = 5; c.cut[4] = 0; c.misses = 2; c.gap = 2; c.timeout = 3; c.calm = 5; new Trying(c); } } }
test tcMissing [main=TestMissing]: { TestMissing, Trying };
machine TestFiveSampled { start state S { entry { var c: tSetup; c = Setup(AsWritten, 6, 2, 2); c.nodes = 5; c.bounces = 2; new Trying(c); } } }
test tcFiveSampled [main=TestFiveSampled]: { TestFiveSampled, Trying };
machine TestPullsAll { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.write = 5; c.ingest = 1; c.losses = 1; c.hangs = true; new Hearing(c); } } }
test tcPullsAll [main=TestPullsAll]: { TestPullsAll, Hearing };
machine TestPullsReady { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.ready = false; c.write = 5; c.ingest = 1; c.hangs = true; new Hearing(c); } } }
test tcPullsReady [main=TestPullsReady]: { TestPullsReady, Hearing };
machine TestPullsBehind { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.hangs = true; c.behind = 9; c.ingest = 1; new Hearing(c); } } }
test tcPullsBehind [main=TestPullsBehind]: { TestPullsBehind, Hearing };
machine TestPullsLongTrip { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 5); c.call = 16; c.ingest = 1; new Hearing(c); } } }
test tcPullsLongTrip [main=TestPullsLongTrip]: { TestPullsLongTrip, Hearing };

// What it does not stand: the text as it is meant, and an assumption not met.
machine TestNeverReady { start state S { entry { var c: tSetup; c = Setup(AsWritten, 17, 1, 0); c.most = 3; c.fold = false; c.only = "P1"; new Trying(c); } } }
test tcNeverReady [main=TestNeverReady]: { TestNeverReady, Trying };
machine TestHeardTooLate { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.gap = 4; c.fold = false; new Trying(c); } } }
test tcHeardTooLate [main=TestHeardTooLate]: { TestHeardTooLate, Trying };
machine TestPullsLongTripMore { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 6); c.call = 16; new Hearing(c); } } }
test tcPullsLongTripMore [main=TestPullsLongTripMore]: { TestPullsLongTripMore, Hearing };
machine TestPullsLossTrip { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 2); c.losses = 1; new Hearing(c); } } }
test tcPullsLossTrip [main=TestPullsLossTrip]: { TestPullsLossTrip, Hearing };
machine TestPullsReadyLoss { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.ready = false; c.losses = 1; new Hearing(c); } } }
test tcPullsReadyLoss [main=TestPullsReadyLoss]: { TestPullsReadyLoss, Hearing };
machine TestPullsSlowWrites { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.write = 7; new Hearing(c); } } }
test tcPullsSlowWrites [main=TestPullsSlowWrites]: { TestPullsSlowWrites, Hearing };

// Without a rule that the text has.
machine TestFixedWait { start state S { entry { var c: tSetup; c = Setup(FixedWait, 6, 1, 0); c.only = "P1"; new Trying(c); } } }
test tcFixedWait [main=TestFixedWait]: { TestFixedWait, Trying };
machine TestRaisesUnnamed { start state S { entry { var c: tSetup; c = Setup(RaisesUnnamed, 1, 1, 0); c.only = "P1"; new Trying(c); } } }
test tcRaisesUnnamed [main=TestRaisesUnnamed]: { TestRaisesUnnamed, Trying };
machine TestRaisesAlone { start state S { entry { var c: tSetup; c = Setup(RaisesAlone, 1, 0, 0); c.cut[0] = 2; new Trying(c); } } }
test tcRaisesAlone [main=TestRaisesAlone]: { TestRaisesAlone, Trying };
machine TestRaisesAloneFive { start state S { entry { var c: tSetup; c = Setup(RaisesAlone, 1, 0, 0); c.nodes = 5; c.cut[3] = 0; new Trying(c); } } }
test tcRaisesAloneFive [main=TestRaisesAloneFive]: { TestRaisesAloneFive, Trying };
machine TestInMemory { start state S { entry { var c: tSetup; c = Setup(CountsInMemory, 6, 1, 0); c.bounces = 1; new Trying(c); } } }
test tcInMemory [main=TestInMemory]: { TestInMemory, Trying };
machine TestInMemoryTerms { start state S { entry { var c: tSetup; c = Setup(CountsInMemory, 6, 1, 0); c.bounces = 2; c.only = "P1"; new Trying(c); } } }
test tcInMemoryTerms [main=TestInMemoryTerms]: { TestInMemoryTerms, Trying };
machine TestSinceHeard { start state S { entry { var c: tSetup; c = Setup(WaitsSinceHeard, 6, 1, 0); c.only = "P1"; new Trying(c); } } }
test tcSinceHeard [main=TestSinceHeard]: { TestSinceHeard, Trying };
machine TestPullsHangEmpty { start state S { entry { var c: tPulls; c = Pulls(AnswersThroughHang, 1); c.hangs = true; new Hearing(c); } } }
test tcPullsHangEmpty [main=TestPullsHangEmpty]: { TestPullsHangEmpty, Hearing };
machine TestPullsWhenThereIs { start state S { entry { var c: tPulls; c = Pulls(AnswersWhenThereIs, 1); new Hearing(c); } } }
test tcPullsWhenThereIs [main=TestPullsWhenThereIs]: { TestPullsWhenThereIs, Hearing };
machine TestPullsWholeTimeout { start state S { entry { var c: tPulls; c = Pulls(AnswersAtTimeout, 1); c.call = 32; new Hearing(c); } } }
test tcPullsWholeTimeout [main=TestPullsWholeTimeout]: { TestPullsWholeTimeout, Hearing };

// Without a rule that the text does not say, or not clearly. Until it does, these rows are the text.
machine TestSilentAllAlong { start state S { entry { var c: tSetup; c = Setup(SilentAllAlong, 3, 1, 0); new Trying(c); } } }
test tcSilentAllAlong [main=TestSilentAllAlong]: { TestSilentAllAlong, Trying };
machine TestFromTheTerm { start state S { entry { var c: tSetup; c = Setup(WaitsFromTerm, 6, 1, 1); c.begin = 2; c.outage = 4; c.calm = 0; c.only = "P4"; new Trying(c); } } }
test tcFromTheTerm [main=TestFromTheTerm]: { TestFromTheTerm, Trying };
machine TestFailsAndRaises { start state S { entry { var c: tSetup; c = Setup(RaisesIfItFails, 6, 1, 0); c.only = "P1"; new Trying(c); } } }
test tcFailsAndRaises [main=TestFailsAndRaises]: { TestFailsAndRaises, Trying };
machine TestSilentAtStart { start state S { entry { var c: tSetup; c = Setup(SilentAtStart, 1, 0, 0); c.cut[0] = 2; c.bounces = 1; new Trying(c); } } }
test tcSilentAtStart [main=TestSilentAtStart]: { TestSilentAtStart, Trying };
machine TestOldAnswers { start state S { entry { var c: tSetup; c = Setup(OldAnswersCount, 1, 0, 0); c.nodes = 5; c.cut[4] = 0; c.misses = 2; c.gap = 2; c.timeout = 3; c.calm = 5; new Trying(c); } } }
test tcOldAnswers [main=TestOldAnswers]: { TestOldAnswers, Trying };
machine TestPullsHangEntries { start state S { entry { var c: tPulls; c = Pulls(EntriesThroughHang, 1); c.hangs = true; c.behind = 9; c.ingest = 1; new Hearing(c); } } }
test tcPullsHangEntries [main=TestPullsHangEntries]: { TestPullsHangEntries, Hearing };
machine TestPullsCallWhole { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.call = 16; c.losses = 1; new Hearing(c); } } }
test tcPullsCallWhole [main=TestPullsCallWhole]: { TestPullsCallWhole, Hearing };
machine TestPullsAgainWhole { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.ready = false; c.again = 16; new Hearing(c); } } }
test tcPullsAgainWhole [main=TestPullsAgainWhole]: { TestPullsAgainWhole, Hearing };

// Second line of defence: a rule removed that nothing here breaks without.
machine TestUnnamedRunsOut { start state S { entry { var c: tSetup; c = Setup(UnnamedRunsOut, 1, 2, 1); c.outage = 4; c.timeout = 3; c.gap = 2; c.calm = 2; c.fold = true; new Trying(c); } } }
test tcUnnamedRunsOut [main=TestUnnamedRunsOut]: { TestUnnamedRunsOut, Trying };
machine TestAsksOnlyIfMarked { start state S { entry { var c: tSetup; c = Setup(AsksOnlyIfMarked, 6, 1, 0); new Trying(c); } } }
test tcAsksOnlyIfMarked [main=TestAsksOnlyIfMarked]: { TestAsksOnlyIfMarked, Trying };
machine TestAsksOnlyIfMarkedDeaf { start state S { entry { var c: tSetup; c = Setup(AsksOnlyIfMarked, 6, 0, 0); c.cut[0] = 2; c.calm = 20; new Trying(c); } } }
test tcAsksOnlyIfMarkedDeaf [main=TestAsksOnlyIfMarkedDeaf]: { TestAsksOnlyIfMarkedDeaf, Trying };
machine TestFromTheTermUp { start state S { entry { var c: tSetup; c = Setup(WaitsFromTerm, 6, 1, 0); new Trying(c); } } }
test tcFromTheTermUp [main=TestFromTheTermUp]: { TestFromTheTermUp, Trying };

// The situations that matter are reached: each run denies one.
machine TestReachLaterTerm { start state S { entry { var c: tSetup; c = Setup(AsWritten, 6, 1, 0); c.deny = "a leader that needs long registers in a later term"; new Trying(c); } } }
test tcReachLaterTerm [main=TestReachLaterTerm]: { TestReachLaterTerm, Trying };
machine TestReachReadyLate { start state S { entry { var c: tSetup; c = Setup(AsWritten, 6, 1, 0); c.deny = "a leader is ready after the term was raised"; new Trying(c); } } }
test tcReachReadyLate [main=TestReachReadyLate]: { TestReachReadyLate, Trying };
machine TestReachNamedStopped { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 2, 1); c.timeout = 3; c.gap = 2; c.calm = 4; c.deny = "a node that stopped before it was ready is given up"; new Trying(c); } } }
test tcReachNamedStopped [main=TestReachNamedStopped]: { TestReachNamedStopped, Trying };
machine TestReachChooserStopped { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 2, 1); c.timeout = 3; c.gap = 2; c.calm = 4; c.deny = "a chooser goes on after the one that raised the term has stopped"; new Trying(c); } } }
test tcReachChooserStopped [main=TestReachChooserStopped]: { TestReachChooserStopped, Trying };
machine TestReachNamesLate { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.deny = "a chooser names too late"; new Trying(c); } } }
test tcReachNamesLate [main=TestReachNamesLate]: { TestReachNamesLate, Trying };
machine TestReachFindsMarker { start state S { entry { var c: tSetup; c = Setup(AsWritten, 4, 1, 0); c.deny = "a node that has waited long enough finds the marker"; new Trying(c); } } }
test tcReachFindsMarker [main=TestReachFindsMarker]: { TestReachFindsMarker, Trying };
machine TestReachDeafAsks { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.cut[0] = 2; c.deny = "a node that does not hear the leader asks one that does"; new Trying(c); } } }
test tcReachDeafAsks [main=TestReachDeafAsks]: { TestReachDeafAsks, Trying };
machine TestReachThreeMiss { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.nodes = 5; c.cut[4] = 0; c.misses = 2; c.gap = 2; c.timeout = 3; c.calm = 5; c.deny = "a leader is replaced that three of five do not hear at the same time"; new Trying(c); } } }
test tcReachThreeMiss [main=TestReachThreeMiss]: { TestReachThreeMiss, Trying };
machine TestReachLastTerm { start state S { entry { var c: tSetup; c = Setup(AsWritten, 14, 1, 0); c.deny = "the last term that P1 allows"; new Trying(c); } } }
test tcReachLastTerm [main=TestReachLastTerm]: { TestReachLastTerm, Trying };
machine TestReachHangFound { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.hangs = true; c.deny = "a leader whose disk hangs is found silent"; new Hearing(c); } } }
test tcReachHangFound [main=TestReachHangFound]: { TestReachHangFound, Hearing };
machine TestReachCallGivenUp { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.losses = 1; c.deny = "a call without an answer is given up"; new Hearing(c); } } }
test tcReachCallGivenUp [main=TestReachCallGivenUp]: { TestReachCallGivenUp, Hearing };
machine TestReachSlowWrite { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.write = 5; c.deny = "a slow write ends in time"; new Hearing(c); } } }
test tcReachSlowWrite [main=TestReachSlowWrite]: { TestReachSlowWrite, Hearing };

// SPDX-License-Identifier: MIT
// One machine and one test for each row of checks.txt, in its order.

// Choosing (PSrc/Trying.p): three nodes, leader_timeout of 4 ticks, a step within one, and
// a leader that is heard every 3. slow: how long a named node takes to be ready.
fun Setup(rule: tRule, slow: int, crashes: int, restarts: int): tSetup {
  var c: tSetup;
  c.rule = rule; c.nodes = 3; c.timeout = 4; c.prompt = 1; c.gap = 3; c.slow = slow; c.most = 7;
  c.crashes = crashes; c.restarts = restarts; c.calm = 6; c.fold = rule == AsWritten; c.broken = -1;
  return c;
}

// The pull loop (PSrc/Hearing.p): leader_timeout of 16 ticks. A pull is given up after half
// of it, and one that was refused is made again after a quarter.
fun Pulls(rule: tPullRule, delay: int): tPulls {
  var c: tPulls;
  c.rule = rule; c.timeout = 16; c.own = 16; c.delay = delay; c.call = 8; c.again = 4; c.ready = true; c.ticks = 40;
  return c;
}

// The text: each must hold.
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
machine TestRestarts { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.timeout = 3; c.gap = 2; c.calm = 4; c.bounces = 2; new Trying(c); } } }
test tcRestarts [main=TestRestarts]: { TestRestarts, Trying };
machine TestLeaderBack { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.bounces = 1; new Trying(c); } } }
test tcLeaderBack [main=TestLeaderBack]: { TestLeaderBack, Trying };
machine TestDeaf { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.cut[0] = 2; c.calm = 20; new Trying(c); } } }
test tcDeaf [main=TestDeaf]: { TestDeaf, Trying };
machine TestDeafFive { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.nodes = 5; c.cut[3] = 0; c.cut[4] = 0; c.calm = 10; new Trying(c); } } }
test tcDeafFive [main=TestDeafFive]: { TestDeafFive, Trying };
machine TestDeafStops { start state S { entry { var c: tSetup; c = Setup(AsWritten, 4, 1, 1); c.cut[0] = 2; c.timeout = 3; c.gap = 2; c.calm = 4; new Trying(c); } } }
test tcDeafStops [main=TestDeafStops]: { TestDeafStops, Trying };
machine TestMissing { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.nodes = 5; c.cut[4] = 0; c.misses = 2; c.gap = 2; c.timeout = 3; c.calm = 5; new Trying(c); } } }
test tcMissing [main=TestMissing]: { TestMissing, Trying };
machine TestCopied { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.copied += (1); c.copied += (2); c.calm = 10; new Trying(c); } } }
test tcCopied [main=TestCopied]: { TestCopied, Trying };
machine TestOrder { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.timeout = 3; c.gap = 2; c.calm = 4; c.orders = 1; new Trying(c); } } }
test tcOrder [main=TestOrder]: { TestOrder, Trying };
machine TestBroken { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.timeout = 3; c.gap = 2; c.bounces = 1; c.broken = 1; new Trying(c); } } }
test tcBroken [main=TestBroken]: { TestBroken, Trying };
machine TestBrokenStops { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.timeout = 3; c.gap = 2; c.calm = 4; c.broken = 1; c.mends = true; new Trying(c); } } }
test tcBrokenStops [main=TestBrokenStops]: { TestBrokenStops, Trying };
machine TestLinks { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.nodes = 4; c.cut[2] = 0; c.cut[3] = 0; c.timeout = 3; c.gap = 2; c.calm = 0; new Trying(c); } } }
test tcLinks [main=TestLinks]: { TestLinks, Trying };
machine TestHub { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.nodes = 4; c.cut[2] = 0; c.timeout = 3; c.gap = 1; c.calm = 0; new Trying(c); } } }
test tcHub [main=TestHub]: { TestHub, Trying };
machine TestFollowersBack { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 2, 2); c.timeout = 3; c.gap = 2; c.firm = true; c.calm = 9; c.outage = 5; new Trying(c); } } }
test tcFollowersBack [main=TestFollowersBack]: { TestFollowersBack, Trying };
machine TestLinksBack { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.cut[1] = 0; c.cut[2] = 0; c.timeout = 3; c.gap = 2; c.calm = 6; c.heals = true; new Trying(c); } } }
test tcLinksBack [main=TestLinksBack]: { TestLinksBack, Trying };
machine TestOwnTimes { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.timeout = 3; c.gap = 2; c.own[1] = 6; c.own[2] = 6; c.calm = 14; new Trying(c); } } }
test tcOwnTimes [main=TestOwnTimes]: { TestOwnTimes, Trying };
machine TestOwnTimesDeaf { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.timeout = 3; c.gap = 2; c.own[0] = 6; c.own[1] = 6; c.cut[2] = 0; c.calm = 14; new Trying(c); } } }
test tcOwnTimesDeaf [main=TestOwnTimesDeaf]: { TestOwnTimesDeaf, Trying };
machine TestOwnTimesStops { start state S { entry { var c: tSetup; c = Setup(AsWritten, 4, 1, 0); c.timeout = 3; c.gap = 2; c.own[1] = 6; c.calm = 7; new Trying(c); } } }
test tcOwnTimesStops [main=TestOwnTimesStops]: { TestOwnTimesStops, Trying };
machine TestOwnTimesLoss { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.timeout = 3; c.gap = 2; c.nodes = 5; c.own[1] = 6; c.cut[3] = 0; c.cut[4] = 0; c.loses = true; c.calm = 14; new Trying(c); } } }
test tcOwnTimesLoss [main=TestOwnTimesLoss]: { TestOwnTimesLoss, Trying };
machine TestOwnTimesLinks { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.nodes = 4; c.cut[2] = 0; c.cut[3] = 0; c.timeout = 3; c.gap = 2; c.own[2] = 6; c.own[3] = 6; c.calm = 0; new Trying(c); } } }
test tcOwnTimesLinks [main=TestOwnTimesLinks]: { TestOwnTimesLinks, Trying };
machine TestFiveSampled { start state S { entry { var c: tSetup; c = Setup(AsWritten, 6, 2, 2); c.nodes = 5; c.bounces = 2; new Trying(c); } } }
test tcFiveSampled [main=TestFiveSampled]: { TestFiveSampled, Trying };
machine TestStarSampled { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.nodes = 5; c.cut[2] = 0; c.cut[3] = 0; c.timeout = 3; c.gap = 2; c.calm = 3; new Trying(c); } } }
test tcStarSampled [main=TestStarSampled]: { TestStarSampled, Trying };
machine TestLinksBackSampled { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 1); c.nodes = 5; c.cut[2] = 0; c.cut[3] = 0; c.heals = true; c.calm = 9; new Trying(c); } } }
test tcLinksBackSampled [main=TestLinksBackSampled]: { TestLinksBackSampled, Trying };
machine TestFollowersBackSampled { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 4, 4); c.nodes = 5; c.firm = true; c.outage = 12; c.calm = 25; new Trying(c); } } }
test tcFollowersBackSampled [main=TestFollowersBackSampled]: { TestFollowersBackSampled, Trying };
machine TestAllSampled { start state S { entry { var c: tSetup; c = Setup(AsWritten, 5, 2, 2); c.nodes = 5; c.own[1] = 8; c.own[2] = 6; c.bounces = 2; c.orders = 1; c.broken = 4; c.calm = 9; new Trying(c); } } }
test tcAllSampled [main=TestAllSampled]: { TestAllSampled, Trying };
machine TestPullsAll { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.write = 5; c.ingest = 1; c.losses = 1; c.hangs = true; new Hearing(c); } } }
test tcPullsAll [main=TestPullsAll]: { TestPullsAll, Hearing };
machine TestPullsReady { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.ready = false; c.write = 5; c.ingest = 1; c.hangs = true; new Hearing(c); } } }
test tcPullsReady [main=TestPullsReady]: { TestPullsReady, Hearing };
machine TestPullsBehind { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.hangs = true; c.behind = 9; c.ingest = 1; new Hearing(c); } } }
test tcPullsBehind [main=TestPullsBehind]: { TestPullsBehind, Hearing };
machine TestPullsLongTrip { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 5); c.call = 16; c.ingest = 1; new Hearing(c); } } }
test tcPullsLongTrip [main=TestPullsLongTrip]: { TestPullsLongTrip, Hearing };
machine TestPullsCopied { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.copied = true; c.behind = 8; c.ingest = 1; c.losses = 1; c.write = 5; c.hangs = true; new Hearing(c); } } }
test tcPullsCopied [main=TestPullsCopied]: { TestPullsCopied, Hearing };
machine TestPullsLongerLeader { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.own = 64; c.ingest = 1; c.losses = 1; c.write = 16; new Hearing(c); } } }
test tcPullsLongerLeader [main=TestPullsLongerLeader]: { TestPullsLongerLeader, Hearing };
machine TestPullsShorterLeader { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.own = 8; c.ingest = 1; c.losses = 1; c.write = 3; c.hangs = true; new Hearing(c); } } }
test tcPullsShorterLeader [main=TestPullsShorterLeader]: { TestPullsShorterLeader, Hearing };
machine TestPullsShorterLeaderReady { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.own = 8; c.timeout = 32; c.call = 16; c.again = 8; c.ready = false; new Hearing(c); } } }
test tcPullsShorterLeaderReady [main=TestPullsShorterLeaderReady]: { TestPullsShorterLeaderReady, Hearing };

// What it does not stand: the text, and an assumption not met.
machine TestNeverReady { start state S { entry { var c: tSetup; c = Setup(AsWritten, 17, 1, 0); c.most = 3; c.fold = false; c.only = "P1"; new Trying(c); } } }
test tcNeverReady [main=TestNeverReady]: { TestNeverReady, Trying };
machine TestBrokenAlone { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.timeout = 3; c.gap = 2; c.broken = 1; c.only = "P1"; new Trying(c); } } }
test tcBrokenAlone [main=TestBrokenAlone]: { TestBrokenAlone, Trying };
machine TestHeardTooLate { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.gap = 4; c.fold = false; c.only = "P2"; new Trying(c); } } }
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
machine TestCopiedSlices { start state S { entry { var c: tSetup; c = Setup(OnlySlicesCount, 1, 0, 0); c.copied += (1); c.cut[2] = 0; c.calm = 10; new Trying(c); } } }
test tcCopiedSlices [main=TestCopiedSlices]: { TestCopiedSlices, Trying };
machine TestLinksAnswers { start state S { entry { var c: tSetup; c = Setup(AnswersThoughAlone, 1, 0, 0); c.nodes = 4; c.cut[2] = 0; c.cut[3] = 0; c.timeout = 3; c.gap = 2; c.calm = 0; new Trying(c); } } }
test tcLinksAnswers [main=TestLinksAnswers]: { TestLinksAnswers, Trying };
machine TestOrderNeverReads { start state S { entry { var c: tSetup; c = Setup(NeverReads, 1, 0, 0); c.orders = 1; new Trying(c); } } }
test tcOrderNeverReads [main=TestOrderNeverReads]: { TestOrderNeverReads, Trying };
machine TestLinksTakesPlans { start state S { entry { var c: tSetup; c = Setup(TakesPlansAlone, 1, 0, 0); c.nodes = 4; c.cut[2] = 0; c.cut[3] = 0; c.timeout = 3; c.gap = 2; c.calm = 0; new Trying(c); } } }
test tcLinksTakesPlans [main=TestLinksTakesPlans]: { TestLinksTakesPlans, Trying };
machine TestHubTakesPlans { start state S { entry { var c: tSetup; c = Setup(TakesPlansAlone, 1, 1, 0); c.nodes = 4; c.cut[2] = 0; c.timeout = 3; c.gap = 1; c.calm = 0; new Trying(c); } } }
test tcHubTakesPlans [main=TestHubTakesPlans]: { TestHubTakesPlans, Trying };
machine TestOthersNever { start state S { entry { var c: tSetup; c = Setup(OthersNever, 1, 1, 0); c.bounces = 1; new Trying(c); } } }
test tcOthersNever [main=TestOthersNever]: { TestOthersNever, Trying };
machine TestBrokenCounts { start state S { entry { var c: tSetup; c = Setup(NotReadyCounts, 1, 0, 0); c.timeout = 3; c.gap = 2; c.bounces = 1; c.broken = 1; new Trying(c); } } }
test tcBrokenCounts [main=TestBrokenCounts]: { TestBrokenCounts, Trying };
machine TestLeaderBackCounts { start state S { entry { var c: tSetup; c = Setup(RestartedCounts, 1, 0, 0); c.bounces = 1; new Trying(c); } } }
test tcLeaderBackCounts [main=TestLeaderBackCounts]: { TestLeaderBackCounts, Trying };
machine TestLinksTie { start state S { entry { var c: tSetup; c = Setup(AnyInATie, 1, 0, 0); c.nodes = 4; c.cut[2] = 0; c.cut[3] = 0; c.timeout = 3; c.gap = 2; c.calm = 0; new Trying(c); } } }
test tcLinksTie [main=TestLinksTie]: { TestLinksTie, Trying };
machine TestHubTie { start state S { entry { var c: tSetup; c = Setup(AnyInATie, 1, 1, 0); c.nodes = 4; c.cut[2] = 0; c.timeout = 3; c.gap = 1; c.calm = 0; new Trying(c); } } }
test tcHubTie [main=TestHubTie]: { TestHubTie, Trying };
machine TestLinksFromStart { start state S { entry { var c: tSetup; c = Setup(SilentFromStart, 1, 0, 0); c.nodes = 4; c.cut[2] = 0; c.cut[3] = 0; c.timeout = 3; c.gap = 2; c.calm = 0; new Trying(c); } } }
test tcLinksFromStart [main=TestLinksFromStart]: { TestLinksFromStart, Trying };
machine TestHubFromStart { start state S { entry { var c: tSetup; c = Setup(SilentFromStart, 1, 1, 0); c.nodes = 4; c.cut[2] = 0; c.timeout = 3; c.gap = 1; c.calm = 0; new Trying(c); } } }
test tcHubFromStart [main=TestHubFromStart]: { TestHubFromStart, Trying };
machine TestHubSaysItLeads { start state S { entry { var c: tSetup; c = Setup(SaysItLeads, 1, 1, 0); c.nodes = 4; c.cut[2] = 0; c.timeout = 3; c.gap = 1; c.calm = 0; new Trying(c); } } }
test tcHubSaysItLeads [main=TestHubSaysItLeads]: { TestHubSaysItLeads, Trying };
machine TestCopiedNoRequests { start state S { entry { var c: tSetup; c = Setup(PartsNoRequests, 1, 0, 0); c.copied += (1); c.copied += (2); c.calm = 10; c.only = "P2"; new Trying(c); } } }
test tcCopiedNoRequests [main=TestCopiedNoRequests]: { TestCopiedNoRequests, Trying };
machine TestOwnTimesAskers { start state S { entry { var c: tSetup; c = Setup(AskersTimeout, 1, 0, 0); c.timeout = 3; c.gap = 2; c.own[0] = 6; c.own[1] = 6; c.cut[2] = 0; c.calm = 14; new Trying(c); } } }
test tcOwnTimesAskers [main=TestOwnTimesAskers]: { TestOwnTimesAskers, Trying };
machine TestBrokenAtOnce { start state S { entry { var c: tSetup; c = Setup(NamesItAtOnce, 1, 0, 0); c.timeout = 3; c.gap = 2; c.bounces = 1; c.broken = 1; c.only = "P1"; new Trying(c); } } }
test tcBrokenAtOnce [main=TestBrokenAtOnce]: { TestBrokenAtOnce, Trying };
machine TestOwnTimesOwn { start state S { entry { var c: tSetup; c = Setup(CountsByItsOwn, 1, 0, 0); c.only = "P2"; c.timeout = 3; c.gap = 2; c.nodes = 5; c.own[1] = 6; c.cut[3] = 0; c.cut[4] = 0; c.loses = true; c.calm = 14; new Trying(c); } } }
test tcOwnTimesOwn [main=TestOwnTimesOwn]: { TestOwnTimesOwn, Trying };
machine TestPullsHangEmpty { start state S { entry { var c: tPulls; c = Pulls(AnswersThroughHang, 1); c.hangs = true; new Hearing(c); } } }
test tcPullsHangEmpty [main=TestPullsHangEmpty]: { TestPullsHangEmpty, Hearing };
machine TestPullsHangEntries { start state S { entry { var c: tPulls; c = Pulls(EntriesThroughHang, 1); c.hangs = true; c.behind = 9; c.ingest = 1; new Hearing(c); } } }
test tcPullsHangEntries [main=TestPullsHangEntries]: { TestPullsHangEntries, Hearing };
machine TestPullsWhenThereIs { start state S { entry { var c: tPulls; c = Pulls(AnswersWhenThereIs, 1); new Hearing(c); } } }
test tcPullsWhenThereIs [main=TestPullsWhenThereIs]: { TestPullsWhenThereIs, Hearing };
machine TestPullsWholeTimeout { start state S { entry { var c: tPulls; c = Pulls(AnswersAtTimeout, 1); c.call = 32; c.only = "H1"; new Hearing(c); } } }
test tcPullsWholeTimeout [main=TestPullsWholeTimeout]: { TestPullsWholeTimeout, Hearing };
machine TestPullsCallWhole { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.call = 16; c.losses = 1; c.only = "H1"; new Hearing(c); } } }
test tcPullsCallWhole [main=TestPullsCallWhole]: { TestPullsCallWhole, Hearing };
machine TestPullsAgainWhole { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.ready = false; c.again = 16; new Hearing(c); } } }
test tcPullsAgainWhole [main=TestPullsAgainWhole]: { TestPullsAgainWhole, Hearing };
machine TestPullsCopiedSlices { start state S { entry { var c: tPulls; c = Pulls(SlicesOnly, 1); c.copied = true; c.behind = 9; c.ingest = 1; new Hearing(c); } } }
test tcPullsCopiedSlices [main=TestPullsCopiedSlices]: { TestPullsCopiedSlices, Hearing };
machine TestPullsLongerLeaderOwn { start state S { entry { var c: tPulls; c = Pulls(AnswersByItsOwn, 1); c.own = 64; new Hearing(c); } } }
test tcPullsLongerLeaderOwn [main=TestPullsLongerLeaderOwn]: { TestPullsLongerLeaderOwn, Hearing };
machine TestPullsShorterLeaderOwn { start state S { entry { var c: tPulls; c = Pulls(CountsByTheLeaders, 1); c.own = 8; c.ingest = 1; c.losses = 1; c.write = 3; c.hangs = true; new Hearing(c); } } }
test tcPullsShorterLeaderOwn [main=TestPullsShorterLeaderOwn]: { TestPullsShorterLeaderOwn, Hearing };
machine TestPullsShorterLeaderReadyOwn { start state S { entry { var c: tPulls; c = Pulls(CountsByTheLeaders, 1); c.own = 8; c.timeout = 32; c.call = 16; c.again = 8; c.ready = false; new Hearing(c); } } }
test tcPullsShorterLeaderReadyOwn [main=TestPullsShorterLeaderReadyOwn]: { TestPullsShorterLeaderReadyOwn, Hearing };
machine TestPullsShorterLeaderReadyRefused { start state S { entry { var c: tPulls; c = Pulls(RefusedNotCounted, 1); c.own = 8; c.timeout = 32; c.call = 16; c.again = 8; c.ready = false; new Hearing(c); } } }
test tcPullsShorterLeaderReadyRefused [main=TestPullsShorterLeaderReadyRefused]: { TestPullsShorterLeaderReadyRefused, Hearing };

// Second line of defence: a rule removed that nothing here breaks without.
machine TestOthersAtOnce { start state S { entry { var c: tSetup; c = Setup(OthersAtOnce, 1, 1, 0); c.bounces = 1; c.timeout = 3; c.gap = 2; c.calm = 4; new Trying(c); } } }
test tcOthersAtOnce [main=TestOthersAtOnce]: { TestOthersAtOnce, Trying };
machine TestLeaderBackWaits { start state S { entry { var c: tSetup; c = Setup(WaitsAfterRestart, 1, 0, 0); c.bounces = 1; new Trying(c); } } }
test tcLeaderBackWaits [main=TestLeaderBackWaits]: { TestLeaderBackWaits, Trying };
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
machine TestReachNamesLate { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 2, 1); c.timeout = 3; c.gap = 2; c.calm = 4; c.deny = "a chooser names too late"; new Trying(c); } } }
test tcReachNamesLate [main=TestReachNamesLate]: { TestReachNamesLate, Trying };
machine TestReachFindsMarker { start state S { entry { var c: tSetup; c = Setup(AsWritten, 4, 1, 0); c.deny = "a node that has waited long enough finds the marker"; new Trying(c); } } }
test tcReachFindsMarker [main=TestReachFindsMarker]: { TestReachFindsMarker, Trying };
machine TestReachDeafAsks { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.cut[0] = 2; c.deny = "a node that does not hear the leader asks one that does"; new Trying(c); } } }
test tcReachDeafAsks [main=TestReachDeafAsks]: { TestReachDeafAsks, Trying };
machine TestReachThreeMiss { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.nodes = 5; c.cut[4] = 0; c.misses = 2; c.gap = 2; c.timeout = 3; c.calm = 5; c.deny = "a leader is replaced that three of five do not hear at the same time"; new Trying(c); } } }
test tcReachThreeMiss [main=TestReachThreeMiss]: { TestReachThreeMiss, Trying };
machine TestReachLastTerm { start state S { entry { var c: tSetup; c = Setup(AsWritten, 14, 1, 0); c.deny = "the last term that P1 allows"; new Trying(c); } } }
test tcReachLastTerm [main=TestReachLastTerm]: { TestReachLastTerm, Trying };
machine TestReachWithholds { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.nodes = 4; c.cut[2] = 0; c.cut[3] = 0; c.timeout = 3; c.gap = 2; c.calm = 0; c.prompt = 0; c.deny = "a leader does not answer a pull"; new Trying(c); } } }
test tcReachWithholds [main=TestReachWithholds]: { TestReachWithholds, Trying };
machine TestReachAnswersAgain { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 2, 2); c.timeout = 3; c.gap = 2; c.firm = true; c.calm = 9; c.outage = 5; c.deny = "a leader that answered nobody answers again"; new Trying(c); } } }
test tcReachAnswersAgain [main=TestReachAnswersAgain]: { TestReachAnswersAgain, Trying };
machine TestReachReplacedBack { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.cut[1] = 0; c.cut[2] = 0; c.timeout = 3; c.gap = 2; c.calm = 6; c.heals = true; c.deny = "a leader is replaced just after a majority reaches it again"; new Trying(c); } } }
test tcReachReplacedBack [main=TestReachReplacedBack]: { TestReachReplacedBack, Trying };
machine TestReachLinksBackInTime { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.cut[1] = 0; c.cut[2] = 0; c.timeout = 3; c.gap = 2; c.calm = 6; c.heals = true; c.deny = "a leader works again after a majority did not reach it"; new Trying(c); } } }
test tcReachLinksBackInTime [main=TestReachLinksBackInTime]: { TestReachLinksBackInTime, Trying };
machine TestReachLeaderBack { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 0, 0); c.bounces = 1; c.deny = "a leader comes back after a restart and finds that it leads"; new Trying(c); } } }
test tcReachLeaderBack [main=TestReachLeaderBack]: { TestReachLeaderBack, Trying };
machine TestReachFindsRaised { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.timeout = 3; c.gap = 2; c.calm = 4; c.orders = 1; c.deny = "a leader finds in the record that its term is over"; new Trying(c); } } }
test tcReachFindsRaised [main=TestReachFindsRaised]: { TestReachFindsRaised, Trying };
machine TestReachNamesItself { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.nodes = 4; c.cut[2] = 0; c.timeout = 3; c.gap = 1; c.calm = 0; c.deny = "a chooser that ties with the best names itself"; new Trying(c); } } }
test tcReachNamesItself [main=TestReachNamesItself]: { TestReachNamesItself, Trying };
machine TestReachCannotLead { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.timeout = 3; c.gap = 2; c.broken = 1; c.deny = "a node that cannot lead is named"; new Trying(c); } } }
test tcReachCannotLead [main=TestReachCannotLead]: { TestReachCannotLead, Trying };
machine TestReachCannotLeadWait { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.timeout = 3; c.gap = 2; c.calm = 4; c.broken = 1; c.mends = true; c.deny = "a node that cannot lead is named after a wait for the others"; new Trying(c); } } }
test tcReachCannotLeadWait [main=TestReachCannotLeadWait]: { TestReachCannotLeadWait, Trying };
machine TestReachHangFound { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.hangs = true; c.deny = "a leader whose disk hangs is found silent"; new Hearing(c); } } }
test tcReachHangFound [main=TestReachHangFound]: { TestReachHangFound, Hearing };
machine TestReachCallGivenUp { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.losses = 1; c.deny = "a call without an answer is given up"; new Hearing(c); } } }
test tcReachCallGivenUp [main=TestReachCallGivenUp]: { TestReachCallGivenUp, Hearing };
machine TestReachSlowWrite { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.write = 5; c.deny = "a slow write ends in time"; new Hearing(c); } } }
test tcReachSlowWrite [main=TestReachSlowWrite]: { TestReachSlowWrite, Hearing };
machine TestReachToldToCopy { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.copied = true; c.behind = 8; c.ingest = 1; c.losses = 1; c.write = 5; c.hangs = true; c.deny = "a node is told that it has to be copied"; new Hearing(c); } } }
test tcReachToldToCopy [main=TestReachToldToCopy]: { TestReachToldToCopy, Hearing };

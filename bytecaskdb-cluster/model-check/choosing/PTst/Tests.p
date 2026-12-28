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

// Four nodes, so that a majority is three. The leader has just registered, and nobody has its
// marker. The logs are modelled: node 1 has `own` and the others `rest`, 0 for nothing.
// 1 to 9 is the marker of that term, and below 0 is an entry that only this node has.
fun Copying(rule: tRule, own: int, rest: int): tSetup {
  var c: tSetup; var n: int; var log: seq[int];
  c = Setup(rule, 1, 0, 0); c.fold = false; c.nodes = 4; c.timeout = 3; c.gap = 2; c.calm = 0; c.copy = 9;
  while (n < 5) {
    log = default(seq[int]);
    if (n == 1) { log += (0, own); }
    else if (rest != 0) { log += (0, rest); }
    if (n == 0) { log += (sizeof(log), 9); }
    c.logs[n] = log;
    n = n + 1;
  }
  return c;
}
// Only node 1 reaches a majority: the others reach only that one.
fun Star(rule: tRule, own: int, rest: int): tSetup {
  var c: tSetup;
  c = Copying(rule, own, rest); c.cut[2] = 0; c.cut[3] = 2; c.cut[0] = 3;
  return c;
}
// A step takes less than a tick, a copy more than twice leader_timeout, and P3 allows two such
// copies on top.
fun Longer(c: tSetup): tSetup {
  c.prompt = 0; c.timeout = 6; c.gap = 3; c.copy = 14; c.more = 28;
  return c;
}
// The same with a copy of five times leader_timeout.
fun Long(rule: tRule): tSetup {
  var c: tSetup;
  c = Star(rule, -1, 8); c.prompt = 0; c.copy = 15; c.more = 45;
  return c;
}
// Node 3 is away, and so is the link of the other two that need node 1 now.
fun OneAway(rule: tRule): tSetup {
  var c: tSetup;
  c = Copying(rule, -1, 8); c.cut[2] = 0; c.cut[3] = 2; c.cut[0] = 3; c.cut[1] = 3;
  return c;
}
// Five nodes. The nodes 0 and 2 have markers that nobody else has, and reach node 1 only.
fun Two(rule: tRule): tSetup {
  var c: tSetup;
  c = Copying(rule, -1, 0); c.nodes = 5; c.prompt = 0; c.leaves += (0); c.leaves += (2); c.cut[2] = 0;
  c.logs[2] += (0, 8); c.unpulled += (2);
  return c;
}
// Every node has its own marker of a term in which no majority pulled from it.
fun NobodyCan(rule: tRule): tSetup {
  var c: tSetup; var n: int;
  c = Copying(rule, 6, 0); c.crashes = 1;
  while (n < 4) {
    c.unpulled += (n);
    if (n > 0) { c.logs[n] = default(seq[int]); c.logs[n] += (0, n + 5); }
    n = n + 1;
  }
  return c;
}
// Node 0 is named and has not registered. It does not reach two of five, and node 1 has five times
// its leader_timeout.
fun Refused(rule: tRule): tSetup {
  var c: tSetup;
  c = Setup(rule, 1, 0, 0); c.nodes = 5; c.timeout = 3; c.gap = 2; c.own[1] = 16; c.cut[3] = 0; c.cut[4] = 0;
  c.named = true; c.calm = 14;
  return c;
}
fun Hangs(rule: tRule): tSetup {
  var c: tSetup;
  c = Setup(rule, 1, 0, 0); c.timeout = 4; c.gap = 2; c.broken = 1; c.hangs = true; c.asksAll = true;
  return c;
}
// The leader, node 0, does not reach node 3, and node 1 is degraded.
fun Degraded(rule: tRule): tSetup {
  var c: tSetup;
  c = Copying(rule, 8, 8); c.degraded += (1); c.cut[3] = 0;
  return c;
}
// Three nodes, and node 2 is away.
fun TwoLeft(rule: tRule): tSetup {
  var c: tSetup;
  c = Setup(rule, 1, 0, 0); c.timeout = 3; c.gap = 2; c.cut[2] = 0; c.cut[1] = 2; c.calm = 14;
  return c;
}
// Four nodes, node 1 is degraded and node 3 is away.
fun DegradedAway(rule: tRule): tSetup {
  var c: tSetup;
  c = Degraded(rule); c.cut[1] = 3; c.cut[2] = 3; c.calm = 14;
  return c;
}
// The same, but the disk of node 1 is full.
fun FullDisk(rule: tRule): tSetup {
  var c: tSetup;
  c = Copying(rule, 8, 8); c.full += (1); c.cut[3] = 0;
  return c;
}
// Four nodes with the same log. One link is down, and one node stops.
fun Hub(rule: tRule): tSetup {
  var c: tSetup;
  c = Copying(rule, 8, 8); c.gap = 1; c.crashes = 1; c.cut[2] = 0;
  return c;
}
// Three nodes, and nobody reaches the leader until the links come back. The others have no data.
fun Empty(rule: tRule): tSetup {
  var c: tSetup;
  c = Setup(rule, 1, 0, 0); c.timeout = 3; c.gap = 2; c.cut[1] = 0; c.cut[2] = 0; c.heals = true; c.calm = 14;
  c.empty += (1); c.empty += (2);
  return c;
}
fun EmptyCopied(rule: tRule): tSetup {
  var c: tSetup;
  c = Copying(rule, 0, 0); c.nodes = 3; c.logs[1] = default(seq[int]); c.copy = 3; c.calm = 14;
  c.cut[1] = 0; c.cut[2] = 0; c.heals = true; c.empty += (1); c.empty += (2);
  return c;
}
// Three nodes. The leader has a marker that nobody else has, and its next promotion never ends. Node 1
// has one that node 2 does not have, and nobody pulled from it.
fun InTurn(rule: tRule): tSetup {
  var c: tSetup;
  c = Copying(rule, 8, 7); c.nodes = 3; c.logs[1] = default(seq[int]); c.logs[1] += (0, 7); c.logs[1] += (1, 8);
  c.unpulled += (1); c.broken = 0; c.hangs = true; c.asksAll = true; c.bounces = 1;
  return c;
}
// Three nodes with the same log, and the disk of the leader is full. leader_timeout is 2.
fun FullLeads(rule: tRule): tSetup {
  var c: tSetup;
  c = Copying(rule, 8, 8); c.nodes = 3; c.full += (0); c.timeout = 2; c.gap = 1; c.prompt = 0; c.slow = 7;
  return c;
}
// Five nodes with the same log, and two full disks, on which a marker still fits. P3 allows twice
// leader_timeout on top for each of the two, which may lead once.
fun FullTwo(rule: tRule): tSetup {
  var c: tSetup;
  c = Copying(rule, 8, 8); c.nodes = 5; c.full += (0); c.full += (1); c.fits = true; c.timeout = 2; c.gap = 1; c.prompt = 0;
  c.more = 8;
  return c;
}
// Terms (PSrc/Turns.p). slow: how long a healthy node needs to be ready. leader_timeout is 2.
fun Terms(rule: tTurnRule, slow: int, limit: int, reach: tReach): tTurnSetup {
  var c: tTurnSetup;
  c.rule = rule; c.nodes = 3; c.ranks = 3; c.slow = slow; c.limit = limit; c.reach = reach;
  return c;
}
// Five nodes, and two of them, next to each other in the list, are broken.
fun TermsFive(rule: tTurnRule, one: tKind, other: tKind, reach: tReach): tTurnSetup {
  var c: tTurnSetup;
  c = Terms(rule, 2, 12, reach); c.nodes = 5; c.ranks = 2;
  c.kinds += (0, one); c.kinds += (1, other); c.kinds += (2, Works); c.kinds += (3, Works); c.kinds += (4, Works);
  return c;
}

// The text: each must hold.
machine TestStops { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); new Trying(c); } } }
test tcStops [main=TestStops]: { TestStops, Trying };
machine TestSlow { start state S { entry { var c: tSetup; c = Setup(AsWritten, 14, 1, 0); new Trying(c); } } }
test tcSlow [main=TestSlow]: { TestSlow, Trying };
machine TestSlowCall { start state S { entry { var c: tSetup; c = Setup(AsWritten, 14, 1, 0); c.calls = true; new Trying(c); } } }
test tcSlowCall [main=TestSlowCall]: { TestSlowCall, Trying };
machine TestComesBack { start state S { entry { var c: tSetup; c = Setup(AsWritten, 4, 1, 1); c.timeout = 3; c.gap = 2; c.calm = 4; new Trying(c); } } }
test tcComesBack [main=TestComesBack]: { TestComesBack, Trying };
machine TestComesBackCall { start state S { entry { var c: tSetup; c = Setup(AsWritten, 4, 1, 1); c.timeout = 3; c.gap = 2; c.calm = 4; c.calls = true; new Trying(c); } } }
test tcComesBackCall [main=TestComesBackCall]: { TestComesBackCall, Trying };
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
machine TestHub { start state S { entry { var c: tSetup; c = Hub(AsWritten); new Trying(c); } } }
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
machine TestRefused { start state S { entry { var c: tSetup; c = Refused(AsWritten); new Trying(c); } } }
test tcRefused [main=TestRefused]: { TestRefused, Trying };
machine TestAbandoned { start state S { entry { var c: tSetup; c = Star(AsWritten, -1, 0); new Trying(c); } } }
test tcAbandoned [main=TestAbandoned]: { TestAbandoned, Trying };
machine TestAbandonedOld { start state S { entry { var c: tSetup; c = Longer(Star(AsWritten, -1, 8)); new Trying(c); } } }
test tcAbandonedOld [main=TestAbandonedOld]: { TestAbandonedOld, Trying };
machine TestAbandonedOneAway { start state S { entry { var c: tSetup; c = Longer(OneAway(AsWritten)); new Trying(c); } } }
test tcAbandonedOneAway [main=TestAbandonedOneAway]: { TestAbandonedOneAway, Trying };
machine TestAbandonedShort { start state S { entry { var c: tSetup; c = Star(AsWritten, -1, 8); c.copy = 3; new Trying(c); } } }
test tcAbandonedShort [main=TestAbandonedShort]: { TestAbandonedShort, Trying };
machine TestAbandonedTwo { start state S { entry { var c: tSetup; c = Two(AsWritten); new Trying(c); } } }
test tcAbandonedTwo [main=TestAbandonedTwo]: { TestAbandonedTwo, Trying };
machine TestLinksCopied { start state S { entry { var c: tSetup; c = Copying(AsWritten, -1, 8); c.cut[2] = 0; c.cut[3] = 0; new Trying(c); } } }
test tcLinksCopied [main=TestLinksCopied]: { TestLinksCopied, Trying };
machine TestNobodyCan { start state S { entry { var c: tSetup; c = NobodyCan(AsWritten); new Trying(c); } } }
test tcNobodyCan [main=TestNobodyCan]: { TestNobodyCan, Trying };
machine TestHangs { start state S { entry { var c: tSetup; c = Hangs(AsWritten); c.bounces = 1; new Trying(c); } } }
test tcHangs [main=TestHangs]: { TestHangs, Trying };
machine TestHangsStops { start state S { entry { var c: tSetup; c = Hangs(AsWritten); c.crashes = 1; c.calm = 4; c.mends = true; c.outage = 9; new Trying(c); } } }
test tcHangsStops [main=TestHangsStops]: { TestHangsStops, Trying };
machine TestDegraded { start state S { entry { var c: tSetup; c = Degraded(AsWritten); new Trying(c); } } }
test tcDegraded [main=TestDegraded]: { TestDegraded, Trying };
machine TestFull { start state S { entry { var c: tSetup; c = FullDisk(AsWritten); new Trying(c); } } }
test tcFull [main=TestFull]: { TestFull, Trying };
machine TestDegradedThree { start state S { entry { var c: tSetup; c = TwoLeft(AsWritten); c.degraded += (1); new Trying(c); } } }
test tcDegradedThree [main=TestDegradedThree]: { TestDegradedThree, Trying };
machine TestStuckThree { start state S { entry { var c: tSetup; c = TwoLeft(AsWritten); c.stuck += (1); new Trying(c); } } }
test tcStuckThree [main=TestStuckThree]: { TestStuckThree, Trying };
machine TestDegradedAway { start state S { entry { var c: tSetup; c = DegradedAway(AsWritten); new Trying(c); } } }
test tcDegradedAway [main=TestDegradedAway]: { TestDegradedAway, Trying };
machine TestEmpty { start state S { entry { var c: tSetup; c = Empty(AsWritten); new Trying(c); } } }
test tcEmpty [main=TestEmpty]: { TestEmpty, Trying };
machine TestEmptyCopied { start state S { entry { var c: tSetup; c = EmptyCopied(AsWritten); new Trying(c); } } }
test tcEmptyCopied [main=TestEmptyCopied]: { TestEmptyCopied, Trying };
machine TestTurns { start state S { entry { var c: tSetup; c = InTurn(AsWritten); new Trying(c); } } }
test tcTurns [main=TestTurns]: { TestTurns, Trying };
machine TestFullLeads { start state S { entry { var c: tSetup; c = FullLeads(AsWritten); new Trying(c); } } }
test tcFullLeads [main=TestFullLeads]: { TestFullLeads, Trying };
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
machine TestTogetherSampled { start state S { entry { var c: tSetup; c = Copying(AsWritten, 8, 8); c.nodes = 5; c.timeout = 5; c.degraded += (1); c.cut[3] = 0; c.broken = 4; c.hangs = true; c.asksAll = true; c.bounces = 2; c.calm = 9; new Trying(c); } } }
test tcTogetherSampled [main=TestTogetherSampled]: { TestTogetherSampled, Trying };
machine TestTermsThree { start state S { entry { var c: tTurnSetup; c = Terms(TurnAsWritten, 3, 14, ReachesAny); new Turning(c); } } }
test tcTermsThree [main=TestTermsThree]: { TestTermsThree, Turning };
machine TestTermsThreeSlow { start state S { entry { var c: tTurnSetup; c = Terms(TurnAsWritten, 30, 62, ReachesAny); new Turning(c); } } }
test tcTermsThreeSlow [main=TestTermsThreeSlow]: { TestTermsThreeSlow, Turning };
machine TestTermsFive { start state S { entry { var c: tTurnSetup; c = TermsFive(TurnAsWritten, Registers, Registers, ReachesNobody); new Turning(c); } } }
test tcTermsFive [main=TestTermsFive]: { TestTermsFive, Turning };
machine TestTermsFiveHangs { start state S { entry { var c: tTurnSetup; c = TermsFive(TurnAsWritten, Registers, NeverEnds, ReachesAny); new Turning(c); } } }
test tcTermsFiveHangs [main=TestTermsFiveHangs]: { TestTermsFiveHangs, Turning };
machine TestTermsFiveFails { start state S { entry { var c: tTurnSetup; c = TermsFive(TurnAsWritten, Fails, Registers, ReachesAllOrNobody); new Turning(c); } } }
test tcTermsFiveFails [main=TestTermsFiveFails]: { TestTermsFiveFails, Turning };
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
machine TestAbandonedOldLong { start state S { entry { var c: tSetup; c = Long(AsWritten); new Trying(c); } } }
test tcAbandonedOldLong [main=TestAbandonedOldLong]: { TestAbandonedOldLong, Trying };
machine TestTermsFiveTies { start state S { entry { var c: tTurnSetup; c = TermsFive(TurnAsWritten, Registers, Registers, ReachesAllOrNobody); c.limit = 20; new Turning(c); } } }
test tcTermsFiveTies [main=TestTermsFiveTies]: { TestTermsFiveTies, Turning };
machine TestFullTwo { start state S { entry { var c: tSetup; c = FullTwo(AsWritten); new Trying(c); } } }
test tcFullTwo [main=TestFullTwo]: { TestFullTwo, Trying };
machine TestTermsFiveStep { start state S { entry { var c: tTurnSetup; c = TermsFive(TurnAsWritten, Fails, Registers, ReachesAny); c.limit = 20; new Turning(c); } } }
test tcTermsFiveStep [main=TestTermsFiveStep]: { TestTermsFiveStep, Turning };
machine TestTermsThreeTooSlow { start state S { entry { var c: tTurnSetup; c = Terms(TurnAsWritten, 32, 100, ReachesNobody); c.kinds += (0, Registers); c.kinds += (1, Works); c.kinds += (2, Works); new Turning(c); } } }
test tcTermsThreeTooSlow [main=TestTermsThreeTooSlow]: { TestTermsThreeTooSlow, Turning };
machine TestTermsFiveTooSlow { start state S { entry { var c: tTurnSetup; c = TermsFive(TurnAsWritten, Registers, Registers, ReachesNobody); c.slow = 7; c.limit = 60; new Turning(c); } } }
test tcTermsFiveTooSlow [main=TestTermsFiveTooSlow]: { TestTermsFiveTooSlow, Turning };

// Some of the last ones, with a rule that the text does not have.
machine TestAbandonedOldLongKeeps { start state S { entry { var c: tSetup; c = Long(KeepsItsSource); new Trying(c); } } }
test tcAbandonedOldLongKeeps [main=TestAbandonedOldLongKeeps]: { TestAbandonedOldLongKeeps, Trying };
machine TestTurnsKeeps { start state S { entry { var c: tSetup; c = InTurn(KeepsItsSource); new Trying(c); } } }
test tcTurnsKeeps [main=TestTurnsKeeps]: { TestTurnsKeeps, Trying };
machine TestFullTwoMarkers { start state S { entry { var c: tSetup; c = FullTwo(MarkersDoNotEnd); new Trying(c); } } }
test tcFullTwoMarkers [main=TestFullTwoMarkers]: { TestFullTwoMarkers, Trying };
machine TestTermsFiveMarkers { start state S { entry { var c: tTurnSetup; c = TermsFive(TurnMarkersOnly, Registers, Registers, ReachesAny); c.only = "N2"; new Turning(c); } } }
test tcTermsFiveMarkers [main=TestTermsFiveMarkers]: { TestTermsFiveMarkers, Turning };
machine TestTermsFiveStepMarkers { start state S { entry { var c: tTurnSetup; c = TermsFive(TurnMarkersOnly, Fails, Registers, ReachesAny); c.only = "N2"; new Turning(c); } } }
test tcTermsFiveStepMarkers [main=TestTermsFiveStepMarkers]: { TestTermsFiveStepMarkers, Turning };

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
machine TestInMemoryTerms { start state S { entry { var c: tSetup; c = Setup(CountsInMemory, 6, 1, 0); c.bounces = 2; c.calm = 0; c.only = "P1"; new Trying(c); } } }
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
machine TestCopiedSlices { start state S { entry { var c: tSetup; c = Setup(RefusalsDoNotCount, 1, 0, 0); c.copied += (1); c.cut[2] = 0; c.calm = 10; new Trying(c); } } }
test tcCopiedSlices [main=TestCopiedSlices]: { TestCopiedSlices, Trying };
machine TestLinksAnswers { start state S { entry { var c: tSetup; c = Setup(AnswersThoughAlone, 1, 0, 0); c.nodes = 4; c.cut[2] = 0; c.cut[3] = 0; c.timeout = 3; c.gap = 2; c.calm = 0; new Trying(c); } } }
test tcLinksAnswers [main=TestLinksAnswers]: { TestLinksAnswers, Trying };
machine TestOrderNeverReads { start state S { entry { var c: tSetup; c = Setup(NeverReads, 1, 0, 0); c.orders = 1; new Trying(c); } } }
test tcOrderNeverReads [main=TestOrderNeverReads]: { TestOrderNeverReads, Trying };
machine TestHubTakesPlans { start state S { entry { var c: tSetup; c = Hub(TakesPlansAlone); new Trying(c); } } }
test tcHubTakesPlans [main=TestHubTakesPlans]: { TestHubTakesPlans, Trying };
machine TestOthersNever { start state S { entry { var c: tSetup; c = Setup(OthersNever, 1, 1, 0); c.bounces = 1; new Trying(c); } } }
test tcOthersNever [main=TestOthersNever]: { TestOthersNever, Trying };
machine TestBrokenCounts { start state S { entry { var c: tSetup; c = Setup(NotReadyCounts, 1, 0, 0); c.timeout = 3; c.gap = 2; c.bounces = 1; c.broken = 1; new Trying(c); } } }
test tcBrokenCounts [main=TestBrokenCounts]: { TestBrokenCounts, Trying };
machine TestLeaderBackCounts { start state S { entry { var c: tSetup; c = Setup(RestartedCounts, 1, 0, 0); c.bounces = 1; new Trying(c); } } }
test tcLeaderBackCounts [main=TestLeaderBackCounts]: { TestLeaderBackCounts, Trying };
machine TestHubFromStart { start state S { entry { var c: tSetup; c = Hub(SilentFromStart); new Trying(c); } } }
test tcHubFromStart [main=TestHubFromStart]: { TestHubFromStart, Trying };
machine TestHubSaysItLeads { start state S { entry { var c: tSetup; c = Hub(SaysItLeads); new Trying(c); } } }
test tcHubSaysItLeads [main=TestHubSaysItLeads]: { TestHubSaysItLeads, Trying };
machine TestCopiedNoRequests { start state S { entry { var c: tSetup; c = Setup(StopsPulling, 1, 0, 0); c.copied += (1); c.copied += (2); c.calm = 10; c.only = "P2"; new Trying(c); } } }
test tcCopiedNoRequests [main=TestCopiedNoRequests]: { TestCopiedNoRequests, Trying };
machine TestPartsCount { start state S { entry { var c: tSetup; c = Copying(PartsCount, -1, 8); c.cut[2] = 0; c.cut[3] = 0; c.copy = 99; new Trying(c); } } }
test tcPartsCount [main=TestPartsCount]: { TestPartsCount, Trying };
machine TestAbandonedOldNoParts { start state S { entry { var c: tSetup; c = Longer(Star(NoPartsAlone, -1, 8)); new Trying(c); } } }
test tcAbandonedOldNoParts [main=TestAbandonedOldNoParts]: { TestAbandonedOldNoParts, Trying };
machine TestOwnTimesAskers { start state S { entry { var c: tSetup; c = Setup(AskersTimeout, 1, 0, 0); c.timeout = 3; c.gap = 2; c.own[0] = 6; c.own[1] = 6; c.cut[2] = 0; c.calm = 14; new Trying(c); } } }
test tcOwnTimesAskers [main=TestOwnTimesAskers]: { TestOwnTimesAskers, Trying };
machine TestBrokenAtOnce { start state S { entry { var c: tSetup; c = Setup(NamesItAtOnce, 1, 0, 0); c.timeout = 3; c.gap = 2; c.bounces = 1; c.broken = 1; c.only = "P1"; new Trying(c); } } }
test tcBrokenAtOnce [main=TestBrokenAtOnce]: { TestBrokenAtOnce, Trying };
machine TestOwnTimesOwn { start state S { entry { var c: tSetup; c = Setup(CountsByItsOwn, 1, 0, 0); c.only = "P2"; c.timeout = 3; c.gap = 2; c.nodes = 5; c.own[1] = 6; c.cut[3] = 0; c.cut[4] = 0; c.loses = true; c.calm = 14; new Trying(c); } } }
test tcOwnTimesOwn [main=TestOwnTimesOwn]: { TestOwnTimesOwn, Trying };
machine TestRefusedForgotten { start state S { entry { var c: tSetup; c = Refused(RefusedForgotten); new Trying(c); } } }
test tcRefusedForgotten [main=TestRefusedForgotten]: { TestRefusedForgotten, Trying };
machine TestAbandonedCan { start state S { entry { var c: tSetup; c = Star(UnpulledCanLead, -1, 0); new Trying(c); } } }
test tcAbandonedCan [main=TestAbandonedCan]: { TestAbandonedCan, Trying };
machine TestTurnsNot { start state S { entry { var c: tSetup; c = InTurn(BestEachTime); new Trying(c); } } }
test tcTurnsNot [main=TestTurnsNot]: { TestTurnsNot, Trying };
machine TestTermsNever { start state S { entry { var c: tTurnSetup; c = Terms(TurnNever, 3, 14, ReachesAny); new Turning(c); } } }
test tcTermsNever [main=TestTermsNever]: { TestTermsNever, Turning };
machine TestTermsByPlace { start state S { entry { var c: tTurnSetup; c = Terms(TurnByPlace, 3, 14, ReachesAny); new Turning(c); } } }
test tcTermsByPlace [main=TestTermsByPlace]: { TestTermsByPlace, Turning };
machine TestFullLeadsMarker { start state S { entry { var c: tSetup; c = FullLeads(SinceLastMarker); c.only = "P3"; new Trying(c); } } }
test tcFullLeadsMarker [main=TestFullLeadsMarker]: { TestFullLeadsMarker, Trying };
machine TestTermsSinceMarker { start state S { entry { var c: tTurnSetup; c = Terms(WaitSinceMarker, 3, 40, ReachesAny); new Turning(c); } } }
test tcTermsSinceMarker [main=TestTermsSinceMarker]: { TestTermsSinceMarker, Turning };
machine TestFullLeadsCan { start state S { entry { var c: tSetup; c = FullLeads(BrokeCanLead); new Trying(c); } } }
test tcFullLeadsCan [main=TestFullLeadsCan]: { TestFullLeadsCan, Trying };
machine TestNobodyCanNever { start state S { entry { var c: tSetup; c = NobodyCan(NeverNamesIt); new Trying(c); } } }
test tcNobodyCanNever [main=TestNobodyCanNever]: { TestNobodyCanNever, Trying };
machine TestHangsCan { start state S { entry { var c: tSetup; c = Hangs(OpenCanLead); c.bounces = 1; new Trying(c); } } }
test tcHangsCan [main=TestHangsCan]: { TestHangsCan, Trying };
machine TestDegradedPulls { start state S { entry { var c: tSetup; c = Degraded(UnableCounts); new Trying(c); } } }
test tcDegradedPulls [main=TestDegradedPulls]: { TestDegradedPulls, Trying };
machine TestFullPulls { start state S { entry { var c: tSetup; c = FullDisk(UnableCounts); new Trying(c); } } }
test tcFullPulls [main=TestFullPulls]: { TestFullPulls, Trying };
machine TestDegradedPulled { start state S { entry { var c: tSetup; c = Degraded(UnablePulled); new Trying(c); } } }
test tcDegradedPulled [main=TestDegradedPulled]: { TestDegradedPulled, Trying };
machine TestDegradedThreeRaises { start state S { entry { var c: tSetup; c = TwoLeft(AnyoneRaises); c.degraded += (1); new Trying(c); } } }
test tcDegradedThreeRaises [main=TestDegradedThreeRaises]: { TestDegradedThreeRaises, Trying };
machine TestStuckThreeRaises { start state S { entry { var c: tSetup; c = TwoLeft(AnyoneRaises); c.stuck += (1); new Trying(c); } } }
test tcStuckThreeRaises [main=TestStuckThreeRaises]: { TestStuckThreeRaises, Trying };
machine TestDegradedAwayTells { start state S { entry { var c: tSetup; c = DegradedAway(AnyoneTells); new Trying(c); } } }
test tcDegradedAwayTells [main=TestDegradedAwayTells]: { TestDegradedAwayTells, Trying };
machine TestEmptyRaises { start state S { entry { var c: tSetup; c = Empty(AnyoneRaises); new Trying(c); } } }
test tcEmptyRaises [main=TestEmptyRaises]: { TestEmptyRaises, Trying };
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
machine TestPullsCopiedSlices { start state S { entry { var c: tPulls; c = Pulls(SlicesOnly, 1); c.copied = true; new Hearing(c); } } }
test tcPullsCopiedSlices [main=TestPullsCopiedSlices]: { TestPullsCopiedSlices, Hearing };
machine TestPullsCopiedNot { start state S { entry { var c: tPulls; c = Pulls(CopiedDoesNotPull, 1); c.copied = true; c.only = "H3"; new Hearing(c); } } }
test tcPullsCopiedNot [main=TestPullsCopiedNot]: { TestPullsCopiedNot, Hearing };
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
machine TestFailedStays { start state S { entry { var c: tSetup; c = Setup(FailedStays, 1, 0, 0); c.timeout = 3; c.gap = 2; c.bounces = 1; c.broken = 1; new Trying(c); } } }
test tcFailedStays [main=TestFailedStays]: { TestFailedStays, Trying };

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
machine TestReachCannotLead { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.timeout = 3; c.gap = 2; c.broken = 1; c.deny = "a node that cannot lead is named"; new Trying(c); } } }
test tcReachCannotLead [main=TestReachCannotLead]: { TestReachCannotLead, Trying };
machine TestReachCannotLeadWait { start state S { entry { var c: tSetup; c = Setup(AsWritten, 1, 1, 0); c.timeout = 3; c.gap = 2; c.calm = 4; c.broken = 1; c.mends = true; c.deny = "a node that cannot lead is named after a wait for the others"; new Trying(c); } } }
test tcReachCannotLeadWait [main=TestReachCannotLeadWait]: { TestReachCannotLeadWait, Trying };
machine TestReachHangsAgain { start state S { entry { var c: tSetup; c = Hangs(AsWritten); c.crashes = 1; c.calm = 4; c.mends = true; c.outage = 9; c.deny = "a node that cannot lead is named after a wait for the others"; new Trying(c); } } }
test tcReachHangsAgain [main=TestReachHangsAgain]: { TestReachHangsAgain, Trying };
machine TestReachNobodyCan { start state S { entry { var c: tSetup; c = NobodyCan(AsWritten); c.deny = "every node that was asked has said that it cannot lead"; new Trying(c); } } }
test tcReachNobodyCan [main=TestReachNobodyCan]: { TestReachNobodyCan, Trying };
machine TestReachStillOpen { start state S { entry { var c: tSetup; c = Hangs(AsWritten); c.bounces = 1; c.deny = "a node promises, and its promotion of an earlier term has not ended"; new Trying(c); } } }
test tcReachStillOpen [main=TestReachStillOpen]: { TestReachStillOpen, Trying };
machine TestReachNotCounted { start state S { entry { var c: tSetup; c = Degraded(AsWritten); c.deny = "a leader does not count a pull"; new Trying(c); } } }
test tcReachNotCounted [main=TestReachNotCounted]: { TestReachNotCounted, Trying };
machine TestReachRefuses { start state S { entry { var c: tSetup; c = Refused(AsWritten); c.deny = "a leader that has not registered refuses a pull"; new Trying(c); } } }
test tcReachRefuses [main=TestReachRefuses]: { TestReachRefuses, Trying };
machine TestReachBreaks { start state S { entry { var c: tSetup; c = FullLeads(AsWritten); c.deny = "the engine of a leader fails"; new Trying(c); } } }
test tcReachBreaks [main=TestReachBreaks]: { TestReachBreaks, Trying };
machine TestReachCopyComplete { start state S { entry { var c: tSetup; c = Longer(Star(AsWritten, -1, 8)); c.deny = "a copy is complete"; new Trying(c); } } }
test tcReachCopyComplete [main=TestReachCopyComplete]: { TestReachCopyComplete, Trying };
machine TestReachCopied { start state S { entry { var c: tSetup; c = Star(AsWritten, -1, 8); c.copy = 3; c.deny = "a copy is complete"; new Trying(c); } } }
test tcReachCopied [main=TestReachCopied]: { TestReachCopied, Trying };
machine TestReachCopyGivenUp { start state S { entry { var c: tSetup; c = Longer(Star(NoPartsAlone, -1, 8)); c.deny = "a copy is given up"; new Trying(c); } } }
test tcReachCopyGivenUp [main=TestReachCopyGivenUp]: { TestReachCopyGivenUp, Trying };
machine TestReachHangFound { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.hangs = true; c.deny = "a leader whose disk hangs is found silent"; new Hearing(c); } } }
test tcReachHangFound [main=TestReachHangFound]: { TestReachHangFound, Hearing };
machine TestReachCallGivenUp { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.losses = 1; c.deny = "a call without an answer is given up"; new Hearing(c); } } }
test tcReachCallGivenUp [main=TestReachCallGivenUp]: { TestReachCallGivenUp, Hearing };
machine TestReachSlowWrite { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.write = 5; c.deny = "a slow write ends in time"; new Hearing(c); } } }
test tcReachSlowWrite [main=TestReachSlowWrite]: { TestReachSlowWrite, Hearing };
machine TestReachToldToCopy { start state S { entry { var c: tPulls; c = Pulls(PullAsWritten, 1); c.copied = true; c.behind = 8; c.ingest = 1; c.losses = 1; c.write = 5; c.hangs = true; c.deny = "a node is told that it has to be copied"; new Hearing(c); } } }
test tcReachToldToCopy [main=TestReachToldToCopy]: { TestReachToldToCopy, Hearing };
machine TestReachNobodyCanTerms { start state S { entry { var c: tTurnSetup; c = Terms(TurnAsWritten, 3, 14, ReachesAny); c.deny = "nobody that may be named can lead"; new Turning(c); } } }
test tcReachNobodyCanTerms [main=TestReachNobodyCanTerms]: { TestReachNobodyCanTerms, Turning };
machine TestReachBrokenRegisters { start state S { entry { var c: tTurnSetup; c = Terms(TurnAsWritten, 3, 14, ReachesAny); c.deny = "a broken node registers"; new Turning(c); } } }
test tcReachBrokenRegisters [main=TestReachBrokenRegisters]: { TestReachBrokenRegisters, Turning };
machine TestReachBrokenAgain { start state S { entry { var c: tTurnSetup; c = TermsFive(TurnAsWritten, Fails, Registers, ReachesAllOrNobody); c.deny = "a broken node says that it can lead again"; new Turning(c); } } }
test tcReachBrokenAgain [main=TestReachBrokenAgain]: { TestReachBrokenAgain, Turning };
machine TestReachHealthyLeads { start state S { entry { var c: tTurnSetup; c = TermsFive(TurnAsWritten, Registers, Registers, ReachesNobody); c.deny = "a healthy node leads"; new Turning(c); } } }
test tcReachHealthyLeads [main=TestReachHealthyLeads]: { TestReachHealthyLeads, Turning };

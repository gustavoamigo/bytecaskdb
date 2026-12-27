// SPDX-License-Identifier: MIT
// What the test cases start from. Node 0 leads; the letters of the scenarios
// are A for node 0, B for node 1 and C for node 2.

fun Nodes(count: int): set[int] {
  var all: set[int];
  while (sizeof(all) < count) { all += (sizeof(all)); }
  return all;
}

// A rule is taken away, and only a property may fail.
fun Without(c: tCfg, r: tRule): tCfg { c.deny = default(set[string]); return With(c, r); }

// No member of the design's own making pulls below its report.
fun NeverBelow(c: tCfg): tCfg { return Deny(c, "a pull below the member's report"); }

// Three nodes at sequence 2, holding both keys.
fun Start3(): tCfg {
  var c: tCfg;
  c.units += (0, MARK); c.units += (1, BOTH);
  c.at += (0, 2); c.at += (1, 2); c.at += (2, 2);
  c.lists += (0, Nodes(3));
  c.freely = true;
  return c;
}

fun Write1(c: tCfg, a: tKind): tCfg { c.writes += (sizeof(c.writes), a); return c; }
fun Write2(c: tCfg, a: tKind, b: tKind): tCfg { return Write1(Write1(c, a), b); }
fun With(c: tCfg, r: tRule): tCfg { c.rules += (r); return c; }
fun Deny(c: tCfg, what: string): tCfg { c.deny += (what); return c; }
// What step 3 promises, denied in every reference that replaces a leader.
fun OneHistory(c: tCfg): tCfg {
  return Deny(Deny(c, "two nodes that count differ, and neither has a note"),
              "a node counts that is on an abandoned history");
}

// A script: what happens, and to which node.
fun Do1(c: tCfg, a: tAct, n: int): tCfg {
  c.steps += (sizeof(c.steps), (act = a, n = n));
  return c;
}
fun Do2(c: tCfg, a: tAct, n: int, a2: tAct, n2: int): tCfg { return Do1(Do1(c, a, n), a2, n2); }
fun Do3(c: tCfg, a: tAct, n: int, a2: tAct, n2: int, a3: tAct, n3: int): tCfg {
  return Do1(Do2(c, a, n, a2, n2), a3, n3);
}
fun Do4(c: tCfg, a: tAct, n: int, a2: tAct, n2: int, a3: tAct, n3: int, a4: tAct, n4: int): tCfg {
  return Do2(Do2(c, a, n, a2, n2), a3, n3, a4, n4);
}
// The leader `old` has stopped, and node `n` is promoted, its list is saved, and
// it leads.
fun Replace(c: tCfg, old: int, n: int): tCfg {
  return Do4(Do1(c, RESTART_NODES, old), CHOOSE, n, PROMOTE, n, SAVE_LIST, n, START, n);
}

// --- Following and vacuum ---

// A delete and a write above it; any node may lag, restart and vacuum. A
// tombstone goes only after a restart, so a miss needs one.
fun Following(): tCfg {
  var c: tCfg;
  c = Write2(Start3(), DEL0, PUT1);
  c.vacuum = true;
  c.stops = 2;
  return c;
}

// The slice and its reply are in flight, and can be lost.
fun InFlight(): tCfg {
  var c: tCfg;
  c = Following();
  c.stops = 1; c.split = true; c.losses = 1;
  return c;
}

// A plan on two keys, one of whose puts dies: a vacuum past a slow node would
// show it half of the plan.
fun Plans(): tCfg {
  var c: tCfg;
  c = Write1(Write2(Start3(), BOTH, DEL0), PUT1);
  c.vacuum = true;
  c.stops = 1;
  return c;
}

// C has not pulled the delete that A and B hold and may drop.
fun Behind(): tCfg {
  var c: tCfg;
  c = Start3();
  c.units += (2, DEL0); c.units += (3, PUT1);
  c.at[0] = 4; c.at[1] = 4;
  c.vacuum = true;
  return c;
}

fun BehindReplace(): tCfg {
  var c: tCfg;
  c = Behind();
  c.stops = 2; c.replaces = 1;
  return c;
}

// One stop is enough for what must fail.
fun BehindReplaceOnce(): tCfg {
  var c: tCfg;
  c = Behind();
  c.stops = 1; c.replaces = 1;
  return c;
}

// All hold the delete, and nothing above it.
fun DeleteLast(): tCfg {
  var c: tCfg;
  c = Behind();
  c.units -= (3);
  c.at[0] = 3; c.at[1] = 3; c.at[2] = 3;
  c.stops = 2;
  return c;
}

fun AllReported(): tCfg {
  var c: tCfg;
  c = Behind();
  c.at[2] = 4;
  c.stops = 2;
  return c;
}

// 1. B and C have reported 4, and A vacuums. 2. B loses what it had not synced,
// and A starts again and knows no report.
fun ReportLost(): tCfg {
  var c: tCfg;
  c = AllReported();
  c.freely = false;
  c = Do4(c, PULL, 1, PULL, 2, VACUUM, 0, STOP, 1);
  return Do4(c, START, 1, STOP, 0, START, 0, PULL, 1);
}

fun BehindReplaceTwice(): tCfg {
  var c: tCfg;
  c = Behind();
  // Nothing above the delete: the new leaders' markers are.
  c.units -= (3); c.at[0] = 3; c.at[1] = 3;
  c.stops = 2; c.replaces = 2;
  return c;
}

// A dies with three writes only C has pulled, and C is out of reach while B is
// made leader. Both come back above B, are refused, and are copied again below
// where they were.
fun Forked(): tCfg {
  var c: tCfg;
  c = Write1(Write2(Write2(Start3(), PUT1, PUT1), PUT1, BOTH), DEL0);
  c.vacuum = true;
  c.stops = 3; c.replaces = 1;
  c = Do3(c, COMMIT, 0, COMMIT, 0, COMMIT, 0);
  c = Do3(c, PULL, 2, PULL, 2, PULL, 2);
  c = Replace(Do2(c, STOP, 0, STOP, 2), 0, 1);
  c = Do4(c, NAME_LEADER, 0, NAME_LEADER, 2, PULL, 0, PULL, 2);
  c = Do2(c, COPY, 0, COPY, 2);
  return c;
}

// All have reported 5, and one directory goes back to what it was at 2.
fun Restored(): tCfg {
  var c: tCfg;
  c = Behind();
  c.units += (4, PUT1);
  c.at[0] = 5; c.at[1] = 5; c.at[2] = 5;
  c.restores = 1;
  return c;
}

// It asks only after the leader has started again and knows no earlier report.
fun RestoredThenRestart(): tCfg {
  var c: tCfg;
  c = Restored();
  c.stops = 1; c.freely = false;
  c = Do1(Do4(c, PULL, 1, PULL, 2, VACUUM, 0, OLD_DIRECTORY, 2), STOP, 0);
  return Do3(c, START, 0, PULL, 2, PULL, 2);
}

// --- Copying a database to a node ---

// All at 4, with a delete that hides a put in the copy's first file. One node
// loses its disk; the copy may go quiet.
fun Copying(): tCfg {
  var c: tCfg;
  c = Behind();
  c.at[2] = 4;
  c.slowCopy = 2;
  c.disks = 1; c.quiet = 1; c.stops = 1; c.replaces = 1;
  return c;
}

// 1. All have reported 4. B learns it with its next slice, and drops the delete
// and the put below it. 2. C loses its disk and has fetched A's first file, with
// the put, when A dies. 3. B leads, and C goes on with B's second file.
fun CopyFromTwo(): tCfg {
  var c: tCfg;
  c = Write1(Copying(), PUT1);
  c.freely = false;
  c = Do1(Do4(c, PULL, 1, PULL, 2, COMMIT, 0, PULL, 1), VACUUM, 1);
  c = Do4(c, DISK_LOST, 2, COPY_START, 2, COPY_FILE, 2, STOP, 0);
  c = Do1(Replace(c, 0, 1), NAME_LEADER, 2);
  return Do3(c, COPY_START, 2, COPY_FILE, 2, COPY_OPEN, 2);
}

// The leader loses its disk.
fun LeaderDiskLost(): tCfg {
  var c: tCfg;
  c = Write1(Start3(), PUT1);
  c.disks = 1; c.stops = 1; c.replaces = 1;
  return c;
}

// --- Members ---

// The operator takes C out, and the leader may be replaced half way. C may
// still be running with the old list.
fun Removing(): tCfg {
  var c: tCfg;
  c = With(Behind(), KEEP_DIRECTORY);
  c.lists += (1, Nodes(2));
  c.stops = 1; c.replaces = 1;
  return c;
}

// The leader has the new list, and B, which has pulled before, the old one.
fun RemovingTwice(): tCfg {
  var c: tCfg;
  c = Removing();
  c.stops = 2; c.replaces = 2;
  return Do2(c, PULL, 1, NEW_MEMBERS, 0);
}

// 1. A restarts without C in `members`; B still has the old list and has pulled
// before. 2. B's next pull is not its first: A counts it, no longer counts C,
// and tells B that it may vacuum past C. 3. A dies, B leads with the old list
// and takes C back.
fun RemovalHalfDone(): tCfg {
  var c: tCfg;
  c = Removing();
  c.freely = false;
  c = Do1(Do4(c, PULL, 1, NEW_MEMBERS, 0, PULL, 1, COMMIT, 0), PULL, 1);
  c = Replace(Do2(c, VACUUM, 1, STOP, 0), 0, 1);
  c = Do2(c, NAME_LEADER, 2, PULL, 2);
  return Write1(c, PUT1);
}

// C is taken out and given back.
fun Returning(): tCfg {
  var c: tCfg;
  c = Behind();
  c.lists += (1, Nodes(2)); c.lists += (2, Nodes(3));
  c.stops = 1;
  return c;
}

// 1. C is out, and A and B vacuum past it. 2. C is given back and keeps its
// directory.
fun ReturnsAsItWas(): tCfg {
  var c: tCfg;
  c = With(Returning(), KEEP_DIRECTORY);
  c.freely = false;
  c = Do1(Do4(c, NEW_MEMBERS, 0, NEW_MEMBERS, 1, PULL, 1, VACUUM, 0), PULL, 2);
  return Do4(c, NEW_MEMBERS, 0, NEW_MEMBERS, 1, COME_BACK, 2, PULL, 2);
}

// And the leader may be replaced meanwhile.
fun ReturningReplaced(): tCfg {
  var c: tCfg;
  c = Returning();
  c.replaces = 1;
  return c;
}

// C is added to A and B, and the leader may be replaced half way. C keeps the
// copy it has made.
fun Adding(): tCfg {
  var c: tCfg;
  c = With(Write1(Start3(), DEL0), KEEP_DIRECTORY);
  c.at[2] = -1;
  c.lists[0] = Nodes(2); c.lists += (1, Nodes(3));
  c.vacuum = true;
  c.stops = 1; c.replaces = 1;
  return c;
}

// With one more write, for what must fail.
fun AddingOnce(): tCfg {
  var c: tCfg;
  c = Adding();
  c.writes = default(seq[tKind]);
  return Write2(c, BOTH, DEL0);
}

// A is dead and will not come back, or so it seems. B leads, and the two go on.
fun RemovingTheOldLeader(): tCfg {
  var c: tCfg;
  var rest: set[int];
  c = With(Behind(), KEEP_DIRECTORY);
  rest += (1); rest += (2);
  c.lists += (1, rest);
  c.stops = 2; c.replaces = 2; c.stale = true;
  return Replace(Do1(c, STOP, 0), 0, 1);
}

// --- Replacing the leader ---

// Replacements in a row. Old leaders and nodes that were away come back at any
// point, and nodes stop and start while the operator is at work.
fun Replacing(): tCfg {
  var c: tCfg;
  c = Write1(Start3(), PUT1);
  c.stops = 3; c.replaces = 3;
  return OneHistory(c);
}

// And what Node::promote returned may be lost once.
fun ListLost(c: tCfg): tCfg { c.stops = 2; c.replaces = 3; c.listsLost = 1; return c; }

// From where it is most dangerous: A has died with a write that nobody pulled. A
// promotion, or the new leader's start, may also fail.
fun WriteNobodyPulled(): tCfg {
  var c: tCfg;
  c = OneHistory(NobodyPulled());
  c.stops = 3; c.replaces = 2; c.fails = 1;
  return c;
}
fun NobodyPulled(): tCfg {
  var c: tCfg;
  c = Write1(Start3(), PUT1);
  c.units += (2, PUT1); c.at[0] = 3;
  c.stops = 3; c.replaces = 3;
  return Do1(c, STOP, 0);
}

// A slice may still be on its way to a node when the leader stops.
fun ReplacingInFlight(): tCfg {
  var c: tCfg;
  c = Write2(Start3(), PUT1, PUT1);
  c.stops = 2; c.replaces = 2; c.split = true; c.losses = 1;
  return OneHistory(c);
}

fun HandingOver(): tCfg {
  var c: tCfg;
  c = Write2(Start3(), PUT1, PUT1);
  c.planned = true;
  c.stops = 1; c.replaces = 2;
  return OneHistory(c);
}

// A node that was down while the leader was replaced starts with the
// configuration it had.
fun OldConfiguration(): tCfg {
  var c: tCfg;
  c = Write2(Start3(), PUT1, PUT1);
  c.stops = 2; c.replaces = 1; c.stale = true;
  return c;
}

// A serves C while the operator is choosing.
fun NotStopped(): tCfg {
  var c: tCfg;
  c = With(Write1(Start3(), PUT1), LEADER_NOT_STOPPED);
  c.replaces = 1; c.freely = false;
  c = Do2(c, RESTART_NODES, 0, CHOOSE, 1);
  return Do3(c, COMMIT, 0, PULL, 2, PROMOTE, 1);
}

// C applies A's last slice after its position was read.
fun NotRestarted(): tCfg {
  var c: tCfg;
  c = With(ReplacingInFlight(), NO_RESTART);
  c.freely = false;
  c = Do3(c, COMMIT, 0, PULL, 2, STOP, 0);
  return Do4(c, RESTART_NODES, 0, CHOOSE, 1, INGEST, 2, PROMOTE, 1);
}

// B holds A's last write, and C is chosen.
fun LowerChosen(): tCfg {
  var c: tCfg;
  c = With(Replacing(), ANY_NODE);
  c.freely = false;
  return Replace(Do3(c, COMMIT, 0, PULL, 1, STOP, 0), 0, 2);
}

// A dies while C is away, and B leads. A is up again, as a follower or with the
// configuration it had, when C starts with its own old one and asks A.
fun AsksTheOldLeader(again: tAct): tCfg {
  var c: tCfg;
  c = OldConfiguration();
  c.freely = false;
  c = Replace(Do2(c, STOP, 2, STOP, 0), 0, 1);
  return Do4(c, COMMIT, 1, again, 0, START, 2, PULL, 2);
}

// Failed writes leave a sequence out, before A's last write and before the next
// leader's first one.
fun GapsElsewhere(): tCfg {
  var c: tCfg;
  c = Start3();
  c.units += (2, GAP); c.units += (3, PUT1); c.at[0] = 4;
  c.writes += (0, GAP); c.writes += (1, PUT1);
  c.stops = 2; c.replaces = 2; c.listsLost = 1;
  return OneHistory(Do1(c, STOP, 0));
}

// The database is older than change markers. A has written its first one, and B
// and C end below it.
fun NoMarkerYet(): tCfg {
  var c: tCfg;
  c.units += (0, BOTH); c.units += (1, MARK);
  c.at += (0, 2); c.at += (1, 1); c.at += (2, 1);
  c.lists += (0, Nodes(3));
  c.freely = true;
  c = Write1(c, PUT1);
  c.stops = 2; c.replaces = 2; c.listsLost = 1;
  return OneHistory(c);
}

// B was chosen while C was away. A and C hold a write that B never had, and both
// must be copied again. One disk can be lost.
fun TwoToCopy(): tCfg {
  var c: tCfg;
  c = Start3();
  c.units += (2, PUT1); c.at[0] = 3; c.at[2] = 3;
  c.slowCopy = 2;
  c.stops = 3; c.replaces = 2; c.disks = 1; c.quiet = 1;
  return OneHistory(Replace(Do2(c, STOP, 2, STOP, 0), 0, 1));
}

// --- Step 3: who counts ---

// 1. A dies with a write nobody pulled. 2. B leads, shows the write absent, and
// dies before anyone pulls. A was started as a follower and has not reached B.
fun OldLeaderReturns(): tCfg {
  var c: tCfg;
  c = NobodyPulled();
  c.freely = false;
  return Do2(Replace(c, 0, 1), NAME_LEADER, 0, STOP, 1);
}

// 1. A dies. 2. B leads and dies before anyone pulls. 3. C leads, with a marker at
// the same sequence as B's. A pulls it. 4. C dies. A and B are asked.
fun LeaderNobodyFollowed(): tCfg {
  var c: tCfg;
  c = Write1(Start3(), PUT1);
  c.stops = 3; c.replaces = 3; c.freely = false;
  c = Replace(Do1(c, STOP, 0), 0, 1);
  c = Replace(Do1(c, STOP, 1), 1, 2);
  c = Do3(c, NAME_LEADER, 0, PULL, 0, STOP, 2);
  return Do2(c, RESTART_NODES, 2, CHOOSE, 0);
}

// 1. A dies with three writes nobody pulled. 2. B leads, commits another write,
// and dies. 3. C leads. B comes back as a follower. C loses its disk before anyone
// pulls. 4. No node counts. A is promoted, leads, shows B's write absent, and
// dies. 5. B is asked. It ends before A's marker, with markers that are not listed.
fun ReturnsBelow(): tCfg {
  var c: tCfg;
  c = Write1(Start3(), PUT1);
  c.units += (2, PUT1); c.units += (3, PUT1); c.units += (4, PUT1); c.at[0] = 5;
  c.stops = 3; c.replaces = 4; c.disks = 1; c.freely = false;
  c = Do2(Replace(Do1(c, STOP, 0), 0, 1), COMMIT, 1, STOP, 1);
  c = Do3(Replace(c, 1, 2), NAME_LEADER, 0, NAME_LEADER, 1, DISK_LOST, 2);
  return Do2(Replace(c, 2, 0), STOP, 0, RESTART_NODES, 0);
}

// No list is kept. 1. A dies with three writes nobody pulled. 2. B leads and commits
// a write that C acknowledges. 3. B dies, and A is up again.
fun TwoHistories(): tCfg {
  var c: tCfg;
  c = With(Write1(Start3(), PUT1), NOT_LISTED);
  c.units += (2, PUT1); c.units += (3, PUT1); c.units += (4, PUT1); c.at[0] = 5;
  c.stops = 2; c.replaces = 2; c.freely = false;
  c = Do2(Replace(Do1(c, STOP, 0), 0, 1), COMMIT, 1, NAME_LEADER, 2);
  c = Do3(c, PULL, 2, PULL, 2, PULL, 2);
  return Do2(c, NAME_LEADER, 0, STOP, 1);
}

// B's marker is one sequence too high: at 3 there is nothing in its log, and A,
// which ends at 3 with a write of its own, seems to be only behind.
fun GapNotSeen(): tCfg {
  var c: tCfg;
  c = With(NobodyPulled(), MARKER_LEAVES_GAP);
  c.freely = false;
  return Do1(Replace(c, 0, 1), NAME_LEADER, 0);
}

// --- Step 4: promoted, and the list not saved ---

// A had two writes that B has not, and B one that C has not. 1. A dies. 2. B is
// promoted, its list is lost, and it stops. 3. C is promoted three times, and each
// time the list is lost. The next promotion fails, and the operator looks for
// another node. C is repaired, and stops too. All may come back in any order.
fun PromotedInTurn(): tCfg {
  var c: tCfg;
  c = Write1(Start3(), PUT1);
  c.units += (2, PUT1); c.units += (3, PUT1); c.at[0] = 4; c.at[1] = 3;
  c.stops = 5; c.replaces = 2; c.listsLost = 5; c.fails = 1;
  c = Do4(OneHistory(c), STOP, 0, RESTART_NODES, 0, CHOOSE, 1, PROMOTE, 1);
  c = Do3(c, LIST_LOST, 1, STOP, 1, GO_BACK, 1);
  c = Do3(c, CHOOSE, 2, PROMOTE, 2, LIST_LOST, 2);
  c = Do4(c, PROMOTE, 2, LIST_LOST, 2, PROMOTE, 2, LIST_LOST, 2);
  return Do4(c, PROMOTE_FAILS, 2, GO_BACK, 2, REPAIRED, 2, STOP, 2);
}

// The same, and B and C are up before anyone else is asked.
fun TwoPromotedReturn(): tCfg {
  var c: tCfg;
  c = PromotedInTurn();
  c.freely = false;
  return Do2(c, START, 1, START, 2);
}

// The first leader has restarted at sequence 3, and written at 4. C has both. A
// and C stop, and B is promoted, with a marker at 3 as well. Its list is lost.
fun SameSequence(): tCfg {
  var c: tCfg;
  c = Write1(Start3(), PUT1);
  c.units += (2, MARK); c.units += (3, PUT1); c.at[0] = 4; c.at[2] = 4;
  c.stops = 4; c.replaces = 2; c.listsLost = 2;
  c = Do4(OneHistory(c), STOP, 0, STOP, 2, RESTART_NODES, 0, CHOOSE, 1);
  return Do2(c, PROMOTE, 1, LIST_LOST, 1);
}

// 1. A dies with a write nobody pulled. 2. B leads, its list is saved, and it dies.
// 3. C is promoted, its list is lost, and it stops. 4. A comes back.
fun OldListNeeded(): tCfg {
  var c: tCfg;
  c = NobodyPulled();
  c.listsLost = 1; c.freely = false;
  c = Do3(Replace(c, 0, 1), STOP, 1, RESTART_NODES, 1, CHOOSE, 2);
  c = Do3(c, PROMOTE, 2, LIST_LOST, 2, STOP, 2);
  return Do2(c, GO_BACK, 2, START, 0);
}

// 1. A, the first leader, stops, is chosen again, and its list is saved. It loses
// its disk before anyone pulls its marker. 2. C holds a write that B has not, and
// is chosen.
fun FirstLeaderAgain(): tCfg {
  var c: tCfg;
  c = Start3();
  c.units += (2, PUT1); c.at[0] = 3; c.at[2] = 3;
  c.stops = 2; c.replaces = 2; c.disks = 1; c.listsLost = 1; c.fails = 1; c.freely = false;
  c = Do3(c, STOP, 0, RESTART_NODES, 0, START, 0);
  c = Do4(c, CHOOSE, 0, PROMOTE, 0, SAVE_LIST, 0, START, 0);
  return Do3(c, DISK_LOST, 0, RESTART_NODES, 0, CHOOSE, 2);
}

// 3. C is promoted, the list is lost, and C goes down. 4. B is chosen, and cannot be
// promoted. C is up again, and has its own marker where A's is listed.
fun PromotedIsBack(): tCfg {
  var c: tCfg;
  c = Do4(FirstLeaderAgain(), PROMOTE, 2, LIST_LOST, 2, STOP, 2, GO_BACK, 2);
  return Do4(c, CHOOSE, 1, PROMOTE_FAILS, 1, GO_BACK, 1, START, 2);
}

// Or: 3. C's promotion throws, and has written its marker. The operator looks for another
// node, and C is repaired.
fun ThrowsWithMarker(): tCfg {
  return Do3(FirstLeaderAgain(), PROMOTE_FAILS_LATE, 2, GO_BACK, 2, REPAIRED, 2);
}

// A and B hold a write that C lacks, and A dies.
fun WriteCLacks(): tCfg {
  var c: tCfg;
  c = Start3();
  c.units += (2, PUT1); c.at[0] = 3; c.at[1] = 3;
  c.stops = 3; c.replaces = 2; c.listsLost = 1; c.fails = 1; c.disks = 1; c.freely = false;
  return Do1(OneHistory(c), STOP, 0);
}

// 1. A dies. B is promoted, its list is lost, and it stops. 2. C is promoted, its list
// is saved, it leads, shows the write absent, and dies. 3. B is up again.
fun NotedBefore(): tCfg {
  var c: tCfg;
  c = Do4(WriteCLacks(), RESTART_NODES, 0, CHOOSE, 1, PROMOTE, 1, LIST_LOST, 1);
  c = Do3(c, STOP, 1, GO_BACK, 1, CHOOSE, 2);
  c = Do4(c, PROMOTE, 2, SAVE_LIST, 2, START, 2, STOP, 2);
  return Do2(c, RESTART_NODES, 2, START, 1);
}

// 1. B leads once, and A after it. B follows A and acknowledges a write that C lacks.
// 2. A dies. B is promoted again, the list is lost, and B stops. 3. C is promoted, the
// list is lost, and its next promotion fails. C is repaired, and B is up again.
fun LedBefore(): tCfg {
  var c: tCfg;
  c = Write1(OneHistory(Start3()), PUT1);
  c.stops = 4; c.replaces = 3; c.listsLost = 2; c.fails = 1; c.freely = false;
  c = Do3(Replace(Do1(c, STOP, 0), 0, 1), NAME_LEADER, 0, PULL, 0, PULL, 0);
  c = Do3(Replace(Do1(c, STOP, 1), 1, 0), NAME_LEADER, 1, PULL, 1, PULL, 1);
  c = Do4(c, PULL, 2, PULL, 2, PULL, 2, PULL, 2);
  c = Do4(c, COMMIT, 0, PULL, 1, STOP, 0, RESTART_NODES, 0);
  c = Do4(c, CHOOSE, 1, PROMOTE, 1, LIST_LOST, 1, STOP, 1);
  c = Do4(c, GO_BACK, 1, CHOOSE, 2, PROMOTE, 2, LIST_LOST, 2);
  return Do4(c, PROMOTE_FAILS, 2, GO_BACK, 2, REPAIRED, 2, START, 1);
}

// B is chosen and closed for its promotion, and its disk is not there.
fun NothingToPromote(): tCfg {
  return Do3(WriteCLacks(), RESTART_NODES, 0, CHOOSE, 1, DISK_LOST, 1);
}

// After FirstLeaderAgain: 3. C is promoted and its list is saved, and it cannot be
// started as leader. It is repaired when step 3 is done again.
fun CannotBeStartedAtFirst(): tCfg {
  var c: tCfg;
  c = FirstLeaderAgain();
  c.replaces = 3;
  c = Do3(c, PROMOTE, 2, SAVE_LIST, 2, START_FAILS, 2);
  return Do3(c, RESTART_NODES, 2, START, 2, REPAIRED, 2);
}

// B is promoted and its list is saved, and it cannot be started as leader. It can
// still be read.
fun CannotBeStarted(): tCfg {
  var c: tCfg;
  c = Do4(WriteCLacks(), RESTART_NODES, 0, CHOOSE, 1, PROMOTE, 1, SAVE_LIST, 1);
  return Do3(c, START_FAILS, 1, RESTART_NODES, 1, START, 1);
}

// A dies with a write nobody pulled. B leads as soon as it is promoted, shows the
// write absent, and is lost before its list is saved. A comes back.
fun ServesEarly(): tCfg {
  var c: tCfg;
  c = With(NobodyPulled(), SERVES_EARLY);
  c.freely = false;
  c = Do3(c, RESTART_NODES, 0, CHOOSE, 1, PROMOTE, 1);
  c = Do3(c, STOP, 1, RESTART_NODES, 1, START, 0);
  return Do2(c, CHOOSE, 0, PROMOTE, 0);
}

// The same, and B commits a write before it is lost, and comes back as well.
fun ServesEarlyLoses(): tCfg {
  var c: tCfg;
  c = With(NobodyPulled(), SERVES_EARLY);
  c.freely = false;
  c = Do4(c, RESTART_NODES, 0, CHOOSE, 1, PROMOTE, 1, COMMIT, 1);
  c = Do4(c, STOP, 1, RESTART_NODES, 1, START, 0, START, 1);
  return Do2(c, CHOOSE, 0, PROMOTE, 0);
}

// --- Lost disks, and no node that counts ---

// A has died with a write nobody pulled, and B leads. A node loses its disk.
fun DiskLost(): tCfg {
  var c: tCfg;
  c = ListLost(WriteNobodyPulled());
  c.fails = 0; c.disks = 1;
  return Replace(c, 0, 1);
}

// Nothing is written any more, so only a write shown absent can come back.
fun OnePromotionFails(c: tCfg): tCfg {
  c.writes = default(seq[tKind]);
  c.fails = 1;
  return c;
}

// B leads. A and C have forked. C's directory was removed for its copy when B
// loses its disk, and A has the only database.
fun OnlyAbandonedLeft(): tCfg {
  var c: tCfg;
  c = Write1(TwoToCopy(), PUT1);
  return Do4(c, NAME_LEADER, 2, PULL, 2, COPY_START, 2, DISK_LOST, 1);
}

// The operator gives up nodes that are only down, and they come back. A has died
// with two writes, B leads and has committed one.
fun GivenUp(): tCfg {
  var c: tCfg;
  c = With(Write2(Start3(), PUT1, PUT1), GIVEN_UP_EARLY);
  c.units += (2, PUT1); c.units += (3, PUT1); c.at[0] = 4;
  c.stops = 3; c.replaces = 3; c.listsLost = 1;
  return OneHistory(Do1(Replace(Do1(c, STOP, 0), 0, 1), COMMIT, 1));
}

// Two nodes. 1. A dies with four writes nobody pulled. 2. B leads, shows them absent
// and commits a write. A is up again as a follower. 3. B's disk is full, and B stops.
// It counts and is chosen, and cannot be promoted. 4. No node counts. A is chosen.
fun TwoNodesDiskFull(): tCfg {
  var c: tCfg;
  c = Write1(Start3(), PUT1);
  while (sizeof(c.units) < 6) { c.units += (sizeof(c.units), PUT1); }
  c.at[0] = 6;
  c.at -= (2); c.lists[0] = Nodes(2);
  c.stops = 3; c.replaces = 3; c.disks = 1; c.listsLost = 1; c.fails = 2;
  c = Do2(Replace(OneHistory(Do1(c, STOP, 0)), 0, 1), COMMIT, 1, NAME_LEADER, 0);
  c = Do4(c, STOP, 1, RESTART_NODES, 1, START, 1, CHOOSE, 1);
  return Do3(c, PROMOTE_FAILS, 1, GO_BACK, 1, CHOOSE, 0);
}

// 5. A cannot be promoted either. Both are repaired, and A is chosen.
fun AbandonedChosen(): tCfg {
  var c: tCfg;
  c = TwoNodesDiskFull();
  c.freely = false;
  return Do4(Do2(c, PROMOTE_FAILS, 0, GO_BACK, 0), REPAIRED, 0, REPAIRED, 1, CHOOSE, 0, PROMOTE, 0);
}

// Three nodes. 1. A dies with four writes nobody pulled. 2. B leads and commits a
// write that C acknowledges. A is up again as a follower. B loses its disk. 3. C is
// chosen, and cannot be promoted. 4. No node counts. A is chosen, and cannot be
// promoted either.
fun NobodyCanBePromoted(): tCfg {
  var c: tCfg;
  c = Write1(Start3(), PUT1);
  while (sizeof(c.units) < 6) { c.units += (sizeof(c.units), PUT1); }
  c.at[0] = 6;
  c.stops = 3; c.replaces = 3; c.disks = 1; c.listsLost = 1; c.fails = 2;
  c = Do2(Replace(OneHistory(Do1(c, STOP, 0)), 0, 1), COMMIT, 1, NAME_LEADER, 2);
  c = Do4(c, PULL, 2, PULL, 2, PULL, 2, NAME_LEADER, 0);
  c = Do4(c, DISK_LOST, 1, RESTART_NODES, 1, CHOOSE, 2, PROMOTE_FAILS, 2);
  return Do4(c, GO_BACK, 2, CHOOSE, 0, PROMOTE_FAILS, 0, GO_BACK, 0);
}

// With vacuum: A has died with a write nobody pulled, and B leads. C is away and
// has not pulled a delete that A and B hold and may drop.
fun DiskLostVacuum(): tCfg {
  var c: tCfg;
  c = Behind();
  c.units += (4, BOTH); c.at[0] = 5;
  c.stops = 3; c.replaces = 3; c.disks = 1;
  return OneHistory(Replace(Do2(c, STOP, 2, STOP, 0), 0, 1));
}

// A is dead and is taken out of `members`. B leads. C, and then B, lose their
// disks, and A can be started.
fun OnlyTheRemovedOneLeft(): tCfg {
  var c: tCfg;
  c = RemovingTheOldLeader();
  c.disks = 2;
  c = Do2(c, NEW_MEMBERS, 1, DISK_LOST, 2);
  return Do1(c, DISK_LOST, 1);
}

// --- Four nodes ---

// D is 3. All that three nodes do, and a disk may be lost.
fun FourNodes(): tCfg {
  var c: tCfg;
  c = Write2(Write2(Write2(Start3(), BOTH, DEL0), PUT1, BOTH), DEL0, PUT1);
  c.at += (3, 2);
  c.lists[0] = Nodes(4);
  c.vacuum = true; c.split = true; c.stale = true;
  c.stops = 6; c.replaces = 5; c.losses = 2; c.disks = 1; c.listsLost = 2; c.fails = 1;
  return OneHistory(c);
}

// PromotedInTurn, and D has what C had and was away.
fun FourPromotedInTurn(): tCfg {
  var c: tCfg;
  var four: tCfg;
  var s: tStep;
  c = PromotedInTurn();
  four = c;
  four.at += (3, c.at[2]);
  four.lists[0] = Nodes(4);
  four.steps = default(seq[tStep]);
  four.stops = 5; four.listsLost = 4;
  four = Do1(four, STOP, 3);
  foreach (s in c.steps) { four = Do1(four, s.act, s.n); }
  return four;
}

// D is added to three members, of which one may be down meanwhile.
fun AddingToThree(): tCfg {
  var c: tCfg;
  c = With(Write2(Write1(Start3(), BOTH), DEL0, PUT1), KEEP_DIRECTORY);
  c.at += (3, -1);
  c.lists += (1, Nodes(4));
  c.vacuum = true;
  c.stops = 4; c.replaces = 2;
  return c;
}

// C is being taken out of four. A has the new list. B and D have the old one,
// and have pulled before.
fun FourRemoving(): tCfg {
  var c: tCfg;
  var rest: set[int];
  c = Removing();
  rest = Nodes(2); rest += (3);
  c.at += (3, 4);
  c.lists[0] = Nodes(4); c.lists[1] = rest;
  c.stops = 2; c.replaces = 1;
  return Do3(c, PULL, 1, PULL, 3, NEW_MEMBERS, 0);
}

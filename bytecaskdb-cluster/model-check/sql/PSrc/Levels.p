// SPDX-License-Identifier: MIT
// A session that changes bytecask.synchronous_commit, and what its next snapshot holds
// (bytecaskdb-sql-layer/docs/cluster_design.md):
// > [sql] *What a connection must see*
//
// One client of one node, one call at a time. Each call is made at 'local' or at 'on',
// as if a SET came before it, or is a CREATE TABLE AS, alone or in a transaction that
// has a 'local' snapshot. Connection.p has one kind of commit and one kind of snapshot.
// Here there are two of each: a commit returns at Ack::Caller or at Ack::Majority, and a
// snapshot is the node's latest state (`mine`) or its committed one (the first `shown`
// entries). One failover may lose what no majority holds, and the node then rewinds, also
// between the wait for a 'local' snapshot and that snapshot.
//
// L1  a snapshot holds every commit of its own connection that returned success, unless
//     the client was told that it is lost
// L2  a client is told of a lost commit only if one of that connection is lost, and once
// L3  a 'local' snapshot never waits for a majority because of a 'local' commit that the
//     node holds
// L4  the snapshots of a new connection hold every commit that had returned success on
//     this node, and whose connection was gone, when its first call began. Except what a
//     failover has lost
// L5  a wait before a snapshot ends by itself, while a leader and a majority are there
// L6  once a commit at Ack::Majority returns success, a majority holds all that its
//     snapshot showed
//
// Taken for granted: wait() answers OtherHistory as soon as the node shows an entry of
// the new leader at or below the position, and the leader refuses a plan whose base is on
// another history.
//
// Not modelled: Unknown and a restart of the node, which a catch_up() covers
// (Connection.p), a second failover, a statement that runs again after a refusal, and
// what a statement binds against (Catalog.p).

enum tLevelRule {
  LevelAsWritten,
  // The text before the fix: a position is left with here = false alone, every snapshot
  // waits for it at the level of its commit, and it is then dropped.
  LevelAsBefore,
  // One rule of the design removed or changed.
  LevelHereLeavesNothing,     // a 'local' commit with here = true leaves no position
  LevelWaitsAsCommitted,      // a committed snapshot waits for it at Ack::Caller
  LevelLocalReadDrops,        // a 'local' snapshot that holds it drops it
  LevelCreateAsDoesNotWait,   // only a session at 'on' waits for it, not CREATE TABLE AS
  LevelAlwaysMajority,        // a 'local' snapshot waits for it at Ack::Majority too
  LevelRefusalReplaces,       // the position of a refusal replaces it
  LevelLostIsReached,         // OtherHistory lets the call go on
  LevelLostStays,             // OtherHistory refuses the call, and the position stays
  LevelGoneLeavesNothing,     // a connection that is gone leaves the node only here = false
  LevelNewWaitsAsCommitted,   // a new connection waits at Ack::Caller, whatever it reads
  LevelKeepsHighest,          // the node keeps one position, the highest of any history
  LevelIgnoresAck,            // a 'local' snapshot waits at Ack::Caller for a commit at Ack::Majority
  LevelKeepsOneAck,           // the node keeps one position of a marker, whatever its Ack
  LevelNewFirstOnly,          // a new connection waits before its first snapshot only
  LevelPinNotChecked,         // a 'local' snapshot is not checked again once it is pinned
  LevelNewTakesAtOnce,        // a new connection takes the watermarks before the orphans have ended
  LevelInsideAtCaller,        // DDL in a 'local' transaction commits at Ack::Caller
  LevelNoOtherHistory,        // the package: wait() never answers OtherHistory
  LevelBaseNotChecked,        // the package: a plan is taken whatever history its base is on
  LevelNewIsTold              // a new connection is refused for a lost commit of another
}

type tLevelConfig = (
  rule: tLevelRule,
  deny: string,       // a situation the run must not reach, to show that it does
  calls: int,
  commits: int,       // of those calls, the ones that write
  leads: bool,        // this node is the leader at first
  failovers: int,     // at most 1
  refusals: int,      // plans that the leader refuses for a conflict
  breaks: int,        // it loses its connection, and opens another
  others: int,        // 'local' commits of another client of this node, which then leaves
  waits: int);        // waits before a snapshot that run out

enum tLevelCall { LevelReadLocal, LevelReadOn, LevelInsertLocal, LevelInsertOn, LevelCreateAs, LevelCreateAsInside }
enum tLevelPc {
  LevelIdle,
  LevelWaits,         // for what its snapshot must hold
  LevelReached,       // the wait has ended, and its 'local' snapshot is not pinned yet
  LevelPinned,        // it has its snapshot, and has not sent its plan
  LevelCommits        // its commit runs
}

// An entry is the epoch of the leader that wrote it, so a place and an epoch name one
// entry, as a sequence and a marker do. `majority` is the Ack it is waited for at, at
// least. at = 0 for none.
type tLevelPos = (at: int, epoch: int, majority: bool);

enum tLevelStep {
  LevelReplicates, LevelFailover, LevelNodeIngests, LevelNodeRewinds, LevelNodeShows,
  LevelClientCalls, LevelClientBreaks, LevelOtherCommits, LevelOtherLeaves,
  LevelWaitEnds, LevelSnapshot, LevelWaitRunsOut, LevelSaidLost, LevelSends,
  LevelReplies, LevelReplyLost, LevelGoneReplies
}

machine Levels {
  var cfg: tLevelConfig;
  var next: seq[(tLevelStep, int)];

  // The leader's log, and how much of it a majority holds.
  var log: seq[int];
  var held: int;
  var epoch: int;

  // This node: its log, and how much of it node.snapshot() shows.
  var mine: seq[int];
  var shown: int;
  var leads: bool;
  // What it keeps for new connections, one place for an epoch and an Ack.
  var kept: map[(int, bool), int];
  var gone: tLevelPos;             // the commit that runs of a connection that is gone

  var other: tLevelPos;            // the last commit of the other client's connection

  // The client's connection and its call.
  var pc: tLevelPc;
  var call: tLevelCall;
  var base: tLevelPos;             // the end of its snapshot
  var running: tLevelPos;          // where its plan was applied
  var own: tLevelPos;              // the position of its last commit
  var refusal: tLevelPos;          // and of what refused it since
  var isNew: bool;                 // its first call has not begun
  var waitsGone: bool;             // that call waits for the commit of `gone`
  var taken: map[(int, bool), int]; // what the node kept when that had ended

  // Only for the properties.
  var acked: seq[tLevelPos];       // L1: its commits that returned success
  var orphaned: seq[tLevelPos];    // L4: those of connections that are gone,
  var owed: seq[tLevelPos];        // and the ones among them that this connection must see

  var calls: int;
  var commits: int;
  var refusals: int;
  var breaks: int;
  var others: int;
  var waits: int;

  start state Run {
    entry (c: tLevelConfig) {
      cfg = c;
      leads = cfg.leads;
      isNew = true;
      send this, eStep;
    }

    on eStep do {
      var s: (tLevelStep, int);
      clusterMay();
      clientMay();
      if (sizeof(next) == 0) {
        assert pc != LevelWaits, "L5 a wait never ends";
        return;
      }
      s = choose(next);
      next = default(seq[(tLevelStep, int)]);
      clusterDoes(s.0, s.1);
      clientDoes(s.0, s.1);
      whatIsShownIsForgotten();
      print format("step {0} {1} | log {2} held {3} | mine {4} shown {5} | {6} {7} own {8} kept {9}",
          s.0, s.1, log, held, mine, shown, pc, call, own, kept);
      send this, eStep;
    }
  }

  fun may(s: tLevelStep, i: int) { next += (sizeof(next), (s, i)); }
  fun ruleIs(r: tLevelRule): bool { return cfg.rule == r; }
  fun reach(what: string) { assert cfg.deny != what, what; }

  // ---- What the design says ------------------------------------------------------------

  // DDL too:
  // > [sql] "used by synchronous_commit = 'on' sessions, by DDL outside a transaction"
  fun readsCommitted(): bool { return call == LevelReadOn || call == LevelInsertOn || call == LevelCreateAs; }
  // > [sql] "DDL in a transaction uses the transaction's snapshot"
  // > [sql] "The transaction then commits at Ack::Majority with all it holds."
  fun atMajority(): bool {
    if (call == LevelCreateAsInside) return !ruleIs(LevelInsideAtCaller);
    return call == LevelInsertOn || call == LevelCreateAs;
  }

  // > [sql] "one from node.db() waits at Ack::Caller, which returns at once while the node holds the write."
  // > [sql] "one from node.snapshot() waits at Ack::Majority."
  fun waitsAtMajority(p: tLevelPos, another: bool): bool {
    if ((p.majority && !ruleIs(LevelIgnoresAck)) || ruleIs(LevelAlwaysMajority)) return true;
    if (ruleIs(LevelAsBefore) || ruleIs(LevelWaitsAsCommitted)) return false;
    if (another && ruleIs(LevelNewWaitsAsCommitted)) return false;
    if (ruleIs(LevelCreateAsDoesNotWait) && call == LevelCreateAs) return false;
    return readsCommitted();
  }

  // > [sql] "A 'local' commit leaves its position with here = true too."
  fun leavesPosition(p: tLevelPos, here: bool) {
    if (here && (p.majority || ruleIs(LevelAsBefore) || ruleIs(LevelHereLeavesNothing))) {
      // At Ack::Majority the node shows it, and with it all that came before.
      if (p.majority) own = default(tLevelPos);
      return;
    }
    own = p;
  }

  // > [sql] "The position of a refusal is kept beside that of a commit, not in its place."
  fun refusalLeaves(p: tLevelPos) {
    if (ruleIs(LevelAsBefore) || ruleIs(LevelRefusalReplaces)) own = default(tLevelPos);
    else if (own.at > 0) reach("R4 a refusal left its position beside that of a commit");
    refusal = p;
  }

  // The connection of a commit that returned success is gone.
  // > [sql] "The node keeps the highest position of each marker and Ack, not one for all markers"
  fun nodeKeeps(p: tLevelPos) {
    var k: (int, bool);
    if (p.at == 0) return;
    if (ruleIs(LevelKeepsHighest)) {
      foreach (k in keys(kept)) {
        if (kept[k] > p.at) return;
      }
      kept = default(map[(int, bool), int]);
    }
    k = (p.epoch, p.majority);
    if (ruleIs(LevelKeepsOneAck)) {
      k = (p.epoch, !p.majority);
      if (k in kept && kept[k] > p.at) return;
      kept -= (k);
      k = (p.epoch, p.majority);
    }
    if (!(k in kept) || kept[k] < p.at) kept[k] = p.at;
  }

  // > [sql] "The connection keeps the position until node.snapshot() shows it"
  // > [sql] "For a watermark of a connection that is gone: drop it and continue."
  fun whatIsShownIsForgotten() {
    var k: (int, bool);
    if (reached(own, true)) own = default(tLevelPos);
    if (reached(refusal, true) || otherHistory(refusal)) refusal = default(tLevelPos);
    foreach (k in keys(kept)) {
      if (isDone(k, kept[k])) kept -= (k);
    }
    if (ruleIs(LevelNewIsTold)) return;
    foreach (k in keys(taken)) {
      if (isDone(k, taken[k])) taken -= (k);
    }
  }

  fun isDone(k: (int, bool), at: int): bool {
    var p: tLevelPos;
    p = (at = at, epoch = k.0, majority = k.1);
    return reached(p, true) || otherHistory(p) || (ruleIs(LevelAsBefore) && reached(p, k.1));
  }

  // ---- The package: wait() -------------------------------------------------------------

  fun holds(entries: seq[int], size: int, p: tLevelPos): bool {
    return p.at <= size && p.at <= sizeof(entries) && entries[p.at - 1] == p.epoch;
  }

  // At Ack::Majority by what node.snapshot() shows, at Ack::Caller by what the node holds.
  fun reached(p: tLevelPos, majority: bool): bool {
    if (p.at == 0) return true;
    if (majority) return holds(log, shown, p);
    return holds(mine, sizeof(mine), p);
  }

  // At both levels by what node.snapshot() shows.
  // > [cluster] "answers OtherHistory where a bare sequence would let the client miss its own write"
  fun otherHistory(p: tLevelPos): bool {
    var i: int;
    if (ruleIs(LevelNoOtherHistory)) return false;
    i = p.at;
    if (shown < i) i = shown;
    return i > 0 && log[i - 1] > p.epoch;
  }

  fun isLost(p: tLevelPos): bool { return !holds(log, sizeof(log), p); }

  // ---- The cluster ---------------------------------------------------------------------

  // How many entries from the start of its log this node has in common with the leader.
  fun common(): int {
    var i: int;
    while (i < sizeof(mine) && i < sizeof(log) && mine[i] == log[i]) i = i + 1;
    return i;
  }

  fun clusterMay() {
    var i: int;
    if (held < sizeof(log)) may(LevelReplicates, 0);
    if (common() < sizeof(mine)) may(LevelNodeRewinds, 0);
    else if (sizeof(mine) < sizeof(log)) may(LevelNodeIngests, 0);
    if (shown < held && shown < common()) may(LevelNodeShows, 0);
    if (epoch < cfg.failovers && sizeof(log) > 0) {
      // > [cluster] "No failover undoes it."
      // The next leader has what a majority holds, and any part of the log after that.
      i = held;
      while (i <= sizeof(log)) {
        may(LevelFailover, i);
        i = i + 1;
      }
    }
  }

  fun clusterDoes(s: tLevelStep, i: int) {
    if (s == LevelReplicates) {
      held = held + 1;
    } else if (s == LevelNodeIngests) {
      mine += (sizeof(mine), log[sizeof(mine)]);
    } else if (s == LevelNodeRewinds) {
      i = common();
      while (sizeof(mine) > i) mine -= (sizeof(mine) - 1);
    } else if (s == LevelNodeShows) {
      shown = shown + 1;
    } else if (s == LevelFailover) {
      epoch = epoch + 1;
      leads = false;
      while (sizeof(log) > i) log -= (sizeof(log) - 1);
      log += (sizeof(log), epoch);
    }
  }

  // ---- The client and its connection ---------------------------------------------------

  fun clientMay() {
    if (pc == LevelIdle && calls < cfg.calls) {
      may(LevelClientCalls, 0);
      may(LevelClientCalls, 1);
      if (commits < cfg.commits) {
        may(LevelClientCalls, 2);
        may(LevelClientCalls, 3);
        may(LevelClientCalls, 4);
        may(LevelClientCalls, 5);
      }
    }
    if (breaks < cfg.breaks && (pc == LevelCommits || (pc == LevelIdle && sizeof(acked) > 0))) may(LevelClientBreaks, 0);
    if (pc == LevelWaits) {
      if (own.at > 0 && otherHistory(own)) may(LevelSaidLost, 0);
      else if (ruleIs(LevelNewIsTold) && lostAmongTaken()) may(LevelSaidLost, 0);
      else if (mayRead() && readsCommitted()) may(LevelSnapshot, 0);
      else if (mayRead()) may(LevelWaitEnds, 0);
      else if (waits < cfg.waits) may(LevelWaitRunsOut, 0);
    }
    if (pc == LevelReached) may(LevelSnapshot, 0);
    if (pc == LevelPinned) {
      // > [sql] "the next plan is refused because its base is on another history"
      if (reachedByLeader(base) || ruleIs(LevelBaseNotChecked)) may(LevelSends, 0);
      else may(LevelSends, 1);
      if (reachedByLeader(base) && refusals < cfg.refusals && sizeof(log) > 0) may(LevelSends, 1);
    }
    if (pc == LevelCommits) replyMay();
    if (others < cfg.others) may(LevelOtherCommits, 0);
    if (other.at > 0) may(LevelOtherLeaves, 0);
    if (gone.at > 0) {
      if (!gone.majority || holds(log, held, gone)) may(LevelGoneReplies, 1);
      else if (isLost(gone)) may(LevelGoneReplies, 0);
    }
  }

  fun reachedByLeader(p: tLevelPos): bool { return p.at == 0 || holds(log, sizeof(log), p); }

  // At Ack::Caller the leader has answered by itself, and its answer may arrive after a
  // failover. At Ack::Majority it waits for the others.
  fun replyMay() {
    if (!running.majority || holds(log, held, running)) may(LevelReplies, 0);
    else if (isLost(running)) may(LevelReplyLost, 0);
  }

  fun lostAmongTaken(): bool {
    var k: (int, bool);
    foreach (k in keys(taken)) {
      if (otherHistory((at = taken[k], epoch = k.0, majority = k.1))) return true;
    }
    return false;
  }

  fun mayRead(): bool {
    var k: (int, bool);
    var p: tLevelPos;
    if (waitsGone || !reached(refusal, true)) return false;
    if (!reached(own, waitsAtMajority(own, false))) return false;
    foreach (k in keys(taken)) {
      p = (at = taken[k], epoch = k.0, majority = k.1);
      if (!reached(p, waitsAtMajority(p, true))) return false;
    }
    return true;
  }

  fun clientDoes(s: tLevelStep, i: int) {
    if (s == LevelClientCalls) {
      calls = calls + 1;
      call = callOf(i);
      if (i > 1) commits = commits + 1;
      pc = LevelWaits;
      if (isNew) {
        isNew = false;
        waitsGone = gone.at > 0;
        if (!waitsGone) takesWhatIsKept();
        else if (ruleIs(LevelNewTakesAtOnce)) taken = kept;
      }
    } else if (s == LevelClientBreaks) {
      connectionBreaks();
    } else if (s == LevelOtherCommits) {
      others = others + 1;
      other = applied(false);
    } else if (s == LevelOtherLeaves) {
      others = cfg.others;
      goneReturns(other, reached(other, false));
      other = default(tLevelPos);
    } else if (s == LevelSaidLost) {
      saidLost();
    } else if (s == LevelWaitRunsOut) {
      waitRunsOut();
    } else if (s == LevelWaitEnds) {
      pc = LevelReached;
    } else if (s == LevelSnapshot) {
      // > [sql] "If one is missing, it drops the snapshot and waits again"
      if (mayRead() || ruleIs(LevelPinNotChecked)) {
        takesSnapshot();
      } else {
        reach("R6 a node rewound between the wait and the snapshot, which lacks the commit");
        pc = LevelWaits;
      }
    } else if (s == LevelSends) {
      if (i == 1) refused();
      else sendsPlan();
    } else if (s == LevelReplies) {
      assert call == LevelInsertLocal || base.at == 0 || holds(log, held, base), "L6 a commit at Ack::Majority read what no majority holds";
      acked += (sizeof(acked), running);
      leavesPosition(running, reached(running, running.majority));
      callEnds();
    } else if (s == LevelReplyLost) {
      callEnds();
    } else if (s == LevelGoneReplies) {
      if (i == 1) goneReturns(gone, reached(gone, gone.majority));
      gone = default(tLevelPos);
      // > [sql] "The new connection takes over the watermarks once the orphaned statements it waits for have finished"
      if (waitsGone) takesWhatIsKept();
      waitsGone = false;
    }
  }

  fun callOf(i: int): tLevelCall {
    if (i == 0) return LevelReadLocal;
    if (i == 1) return LevelReadOn;
    if (i == 2) return LevelInsertLocal;
    if (i == 3) return LevelInsertOn;
    if (i == 4) return LevelCreateAs;
    return LevelCreateAsInside;
  }

  fun callEnds() {
    pc = LevelIdle;
    running = default(tLevelPos);
    base = default(tLevelPos);
  }

  fun takesWhatIsKept() {
    if (!ruleIs(LevelNewTakesAtOnce) || !waitsGone) taken = kept;
    owed = orphaned;
  }

  fun goneReturns(p: tLevelPos, here: bool) {
    orphaned += (sizeof(orphaned), p);
    if (here && (p.majority || ruleIs(LevelAsBefore) || ruleIs(LevelGoneLeavesNothing))) return;
    nodeKeeps(p);
  }

  fun connectionBreaks() {
    var i: int;
    breaks = breaks + 1;
    if (pc == LevelCommits) gone = running;
    while (i < sizeof(acked)) {
      orphaned += (sizeof(orphaned), acked[i]);
      i = i + 1;
    }
    if (!ruleIs(LevelGoneLeavesNothing) || !reached(own, own.majority)) nodeKeeps(own);
    own = default(tLevelPos);
    refusal = default(tLevelPos);
    acked = default(seq[tLevelPos]);
    owed = default(seq[tLevelPos]);
    taken = default(map[(int, bool), int]);
    isNew = true;
    callEnds();
  }

  // > [sql] "the layer drops the connection's stale position and refuses that one call with a class 57 operational error"
  fun saidLost() {
    var i: int;
    var some: bool;
    if (ruleIs(LevelLostIsReached)) {
      own = default(tLevelPos);
      return;
    }
    i = sizeof(acked) - 1;
    while (i >= 0) {
      if (isLost(acked[i])) {
        some = true;
        acked -= (i);
      }
      i = i - 1;
    }
    assert some, "L2 told of a lost commit that is not its own, or again";
    reach("R2 a client was told that its 'local' commit is lost");
    if (!ruleIs(LevelLostStays)) own = default(tLevelPos);
    callEnds();
  }

  fun waitRunsOut() {
    waits = waits + 1;
    assert readsCommitted() || waitsGone || !reached(refusal, true) || own.majority ||
        !reached(own, false) || takenIsMissing(), "L3 a 'local' snapshot waits for a majority because of a 'local' commit";
    if (readsCommitted() && own.at > 0 && !own.majority && reached(own, false)) {
      reach("R1 a committed snapshot was refused because a 'local' commit that this node holds is on no majority");
    }
    if (readsCommitted() && !waitsGone && sizeof(taken) > 0) {
      reach("R3 a committed snapshot of a new connection was refused for a commit whose connection is gone");
    }
    callEnds();
  }

  fun takenIsMissing(): bool {
    var k: (int, bool);
    foreach (k in keys(taken)) {
      if (!reached((at = taken[k], epoch = k.0, majority = k.1), k.1)) return true;
    }
    return false;
  }

  fun takesSnapshot() {
    var i: int;
    while (i < sizeof(acked)) {
      assert reached(acked[i], readsCommitted() || acked[i].majority), "L1 a commit of its own is not in its snapshot";
      if (!readsCommitted() && !reached(acked[i], true)) reach("R5 a 'local' snapshot holds a commit of its own that is on no majority");
      i = i + 1;
    }
    i = 0;
    while (i < sizeof(owed)) {
      assert isLost(owed[i]) || reached(owed[i], readsCommitted() || owed[i].majority), "L4 a commit whose connection is gone is not in the snapshot of a new one";
      i = i + 1;
    }
    if (ruleIs(LevelAsBefore) || (ruleIs(LevelLocalReadDrops) && !readsCommitted())) own = default(tLevelPos);
    // > [sql] "keeps each until node.snapshot() shows it, not only for its first snapshot"
    if (ruleIs(LevelNewFirstOnly)) taken = default(map[(int, bool), int]);
    if (readsCommitted() && shown > 0) base = (at = shown, epoch = log[shown - 1], majority = true);
    if (!readsCommitted() && sizeof(mine) > 0) base = (at = sizeof(mine), epoch = mine[sizeof(mine) - 1], majority = false);
    if (call == LevelReadLocal || call == LevelReadOn) callEnds();
    else pc = LevelPinned;
  }

  fun sendsPlan() {
    running = applied(atMajority());
    pc = LevelCommits;
  }

  fun applied(majority: bool): tLevelPos {
    log += (sizeof(log), epoch);
    if (leads) mine += (sizeof(mine), epoch);
    return (at = sizeof(log), epoch = epoch, majority = majority);
  }

  // The leader answers once its position is committed, and the node waits until it shows it.
  // Where the wait ran out, here = false.
  fun refused() {
    var p: tLevelPos;
    if (reachedByLeader(base)) refusals = refusals + 1;
    held = sizeof(log);
    p = (at = sizeof(log), epoch = log[sizeof(log) - 1], majority = true);
    if (!reached(p, true)) refusalLeaves(p);
    callEnds();
  }
}

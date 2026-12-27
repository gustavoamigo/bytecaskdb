// SPDX-License-Identifier: MIT
// Reads on a node that cannot settle a commit
// (bytecaskdb-sql-layer/docs/cluster_design.md, section of that name): a READ ONLY
// transaction may ask for what the node holds.
//
// One client uses a pool of connections. It wants one row in a table that has no key,
// and inserts again only after a read has shown the row absent. That read is in a
// transaction begun after it lost the outcome, and did not ask for outdated data.
// Transactions of several connections are open side by side, each with one savepoint
// and the modes as the session has them today: READ ONLY set after a SAVEPOINT is
// undone by RELEASE and by ROLLBACK TO, a SET LOCAL by ROLLBACK TO, and the snapshot
// by neither.
//
// The package and the catch-up are reduced further than in Connection.p. That file
// checks them, and that an outdated read leaves a position and a new connection as they
// were.
//
// S2   the table never holds both rows
// S13  no write is decided on a snapshot that was taken without the catch-up
// S14  a transaction that does not ask never reads from such a snapshot. When it was
//      begun after the outcome was lost and shows no row, none is in the leader's log
//      and none can still be applied

enum tOutRule {
  OutAsWritten,
  // One rule of the design removed or changed.
  OutSavepointOpen,  // the setting is taken with a savepoint open
  OutForWriter,      // it is taken in a transaction that may write
  OutForSession,     // it is a setting of the session, and a pool hands the session on
  OutWriterAfter,    // READ ONLY can be changed after
  OutOffAfter,       // the setting can be changed after the first query
  OutHoldsCursor,    // DECLARE ... WITH HOLD is taken, and the cursor outlives the transaction
  OutAfterQuery,     // the setting is taken after the first query too
  OutWritesReadOnly, // DML in a READ ONLY transaction is not refused
  OutSettles,        // such a transaction counts as the catch-up of its node
  OutClientWrites    // the client takes such a read as proof that its row is not there
}

type tOutConfig = (
  rule: tOutRule,
  deny: string,      // a situation the run must not reach, to show that it does
  claim: string,     // "" or the one of S2, S13, S14 that is checked
  pool: int,
  inserts: int,
  txns: int,         // transactions of several statements
  kills: int,        // the node stops and comes back
  crashes: int,      // the leader stops and comes back
  replacements: int, // another node leads; this one may not have counted
  unknowns: int);    // commits that return 08007

type tOutConn = (
  txn: bool,
  readOnly: bool,
  outdated: bool,    // the setting
  since: bool,       // the transaction was begun after the last lost outcome
  snap: int,         // its snapshot, -1 for none
  early: bool,       // the snapshot was taken without the catch-up
  savepoint: bool,   // one is open
  saved: bool,       // the transaction has had its one
  savedReadOnly: bool,
  savedOutdated: bool,
  session: bool,     // rule removed: the session has the setting
  cursor: int);      // rule removed: the snapshot of a cursor held over the end, -1 for none

enum tOutStep {
  // The leader
  OutLeaderApplies,
  // This node
  OutNodeIngests, OutCatchUpSucceeds, OutRepliesCommitted, OutRepliesNotApplied, OutRepliesUnknown,
  // The client: an INSERT of its own transaction, and the statements of the others
  OutInsertAlone, OutBegin, OutBeginReadOnly, OutSavepoint, OutSetReadOnly, OutSetReadWrite, OutSetOutdated,
  OutSetDefault, OutQuery, OutInsertIfAbsent, OutRollbackTo, OutRelease, OutDeclareWithHold, OutFetch, OutEnd,
  // Another client of the pool
  OutOtherClientSets,
  // Crashes and the operator
  OutLeaderCrashes, OutLeaderStarts, OutNodeRestarts, OutOperatorPromotes
}

machine OutdatedReads {
  var cfg: tOutConfig;
  // The steps that may come next. Empty between two steps.
  var next: seq[(tOutStep, int)];
  // The leader's log: the INSERT that wrote each entry, 0 for a marker.
  var log: seq[int];
  var leaderUp: bool;
  var requests: map[int, tRequest];
  var applied: int;
  // Whether the node has to catch up before a new snapshot.
  var unsettled: bool;
  var conns: map[int, tOutConn];
  var belief: tBelief;
  var sure: bool;        // it has its row, and not only from an outdated read
  var waiting: int;      // the INSERT whose commit() runs, 0 for none
  var inserts: int;
  var txns: int;
  var kills: int;
  var crashes: int;
  var replacements: int;
  var unknowns: int;

  start state Run {
    entry (c: tOutConfig) {
      cfg = c;
      leaderUp = true;
      openAll();
      send this, eStep;
    }

    on eStep do {
      var s: (tOutStep, int);
      leaderAndNodeMay();
      if (waiting == 0) clientMay();
      faultsMay();
      if (sizeof(next) == 0) return;
      s = choose(next);
      next = default(seq[(tOutStep, int)]);
      leaderAndNodeDo(s.0, s.1);
      clientDoes(s.0, s.1);
      faultsDo(s.0, s.1);
      print format("step {0} {1} | log {2} up {3} | here {4} unsettled {5} | client {6}",
          s.0, s.1, log, leaderUp, applied, unsettled, belief);
      send this, eStep;
    }
  }

  fun may(s: tOutStep, i: int) { next += (sizeof(next), (s, i)); }
  fun reach(what: string) {
    assert cfg.deny != what, what;
  }
  fun ruleIs(r: tOutRule): bool { return cfg.rule == r; }
  fun checks(claim: string): bool { return cfg.claim == "" || cfg.claim == claim; }

  fun closedTxn(): tOutConn {
    var c: tOutConn;
    c.snap = -1;
    c.cursor = -1;
    return c;
  }

  fun openAll() {
    var i: int;
    i = 1;
    while (i <= cfg.pool) {
      conns[i] = closedTxn();
      i = i + 1;
    }
  }

  // ---- The leader and this node ---------------------------------------------------------

  fun leaderAndNodeMay() {
    var i: int;
    if (leaderUp) {
      foreach (i in keys(requests)) {
        if (requests[i] == InFlight) may(OutLeaderApplies, i);
      }
      if (applied < sizeof(log)) may(OutNodeIngests, 0);
      // The catch_up() and its wait in one step: it takes the end of the log, and comes
      // after the ingest of all of it.
      if (unsettled && applied == sizeof(log)) may(OutCatchUpSucceeds, 0);
    }
    if (waiting != 0) {
      if (requests[waiting] == Applied) may(OutRepliesCommitted, 0);
      if (leaderUp && requests[waiting] != Applied) may(OutRepliesNotApplied, 0);
      if (unknowns < cfg.unknowns) may(OutRepliesUnknown, 0);
    }
  }

  fun leaderAndNodeDo(s: tOutStep, i: int) {
    if (s == OutLeaderApplies) {
      requests[i] = Applied;
      log += (sizeof(log), i);
      if (checks("S2")) assert copies(sizeof(log)) <= 1, "S2 the table holds both rows";
      if (i != waiting) requests -= (i);
    } else if (s == OutNodeIngests) {
      applied = applied + 1;
    } else if (s == OutCatchUpSucceeds) {
      // It settles what has returned Unknown, or ends the session of the process before.
      foreach (i in keys(requests)) {
        if (i != waiting) requests -= (i);
      }
      unsettled = false;
    } else if (s == OutRepliesCommitted) {
      belief = HasRow;
      sure = true;
      requests -= (waiting);
      waiting = 0;
    } else if (s == OutRepliesNotApplied) {
      requests -= (waiting);
      waiting = 0;
    } else if (s == OutRepliesUnknown) {
      unknowns = unknowns + 1;
      if (requests[waiting] != InFlight) requests -= (waiting);
      lostOutcome();
      unsettled = true;
    }
  }

  // ---- The client ----------------------------------------------------------------------

  fun clientMay() {
    var i: int;
    var s: tOutStep;
    var idle: bool;
    if (belief == MayInsert && inserts < cfg.inserts && leaderUp && !unsettled) may(OutInsertAlone, 0);
    i = 1;
    while (i <= cfg.pool) {
      if (conns[i].txn) {
        foreach (s in txnSteps(i)) may(s, i);
      } else {
        if (ruleIs(OutForSession) && !conns[i].session) may(OutOtherClientSets, i);
        // Connections with nothing open are alike: the first one is taken.
        if (txns < cfg.txns && inserts > 0 && !idle) {
          may(OutBegin, i);
          may(OutBeginReadOnly, i);
          idle = true;
        }
      }
      i = i + 1;
    }
  }

  // The statements that a transaction may run and that change something. A refused one
  // aborts the transaction, which is its end.
  fun txnSteps(i: int): set[tOutStep] {
    var r: set[tOutStep];
    var c: tOutConn;
    var snapshot: bool;
    c = conns[i];
    // Its end only makes room for another.
    if (txns < cfg.txns) r += (OutEnd);
    // Modes change nothing for a snapshot that was taken after the catch-up.
    if (c.snap < 0 || c.early || ruleIs(OutAfterQuery)) {
      if (!c.saved) r += (OutSavepoint);
      if (!c.readOnly && !c.outdated) r += (OutSetReadOnly);
    }
    // "The setting is taken only in a READ ONLY transaction, before its first query and
    // with no savepoint open, else 25001. Neither it nor READ ONLY can be changed after."
    if (!c.outdated && (c.readOnly || ruleIs(OutForWriter)) && (c.snap < 0 || ruleIs(OutAfterQuery)) &&
        (!c.savepoint || ruleIs(OutSavepointOpen))) {
      r += (OutSetOutdated);
    }
    if (c.outdated && c.readOnly && ruleIs(OutWriterAfter)) r += (OutSetReadWrite);
    if (c.outdated && c.snap >= 0 && ruleIs(OutOffAfter)) r += (OutSetDefault);
    if (c.savepoint && (c.readOnly != c.savedReadOnly || c.outdated != c.savedOutdated)) {
      r += (OutRollbackTo);
      r += (OutRelease);
    }
    snapshot = c.snap >= 0 || c.outdated || c.session || !unsettled;
    if (snapshot && (c.snap < 0 || tells(c))) r += (OutQuery);
    // "DML, DDL and FOR UPDATE are 25006, and DECLARE ... WITH HOLD is 0A000."
    if (snapshot && (!c.readOnly || ruleIs(OutWritesReadOnly)) && belief != HasRow && inserts < cfg.inserts &&
        leaderUp) {
      r += (OutInsertIfAbsent);
    }
    if (ruleIs(OutHoldsCursor) && c.outdated && c.early && c.cursor < 0) r += (OutDeclareWithHold);
    if (c.cursor >= 0 && !c.outdated) r += (OutFetch);
    return r;
  }

  // Whether a second query on the snapshot changes something or is checked.
  fun tells(c: tOutConn): bool {
    if (c.early && !c.outdated && checks("S14")) return true;
    if (belief != Unsure) return false;
    return copies(c.snap) > 0 || (c.since && !c.outdated) || (c.outdated && ruleIs(OutClientWrites));
  }

  fun clientDoes(s: tOutStep, i: int) {
    if (s == OutInsertAlone) {
      sendInsert();
    } else if (s == OutOtherClientSets) {
      // It wants outdated reads, and had the connection before.
      conns[i].session = true;
    } else if (s == OutBegin || s == OutBeginReadOnly) {
      txns = txns + 1;
      conns[i].txn = true;
      conns[i].readOnly = s == OutBeginReadOnly;
      conns[i].since = true;
    } else if (s == OutSavepoint) {
      conns[i].savepoint = true;
      conns[i].saved = true;
      conns[i].savedReadOnly = conns[i].readOnly;
      conns[i].savedOutdated = conns[i].outdated;
      if (conns[i].outdated) reach("R6 a savepoint is taken in a transaction that reads outdated data");
    } else if (s == OutSetReadOnly) {
      conns[i].readOnly = true;
    } else if (s == OutSetReadWrite) {
      conns[i].readOnly = false;
    } else if (s == OutSetOutdated) {
      conns[i].outdated = true;
    } else if (s == OutSetDefault) {
      conns[i].outdated = false;
    } else if (s == OutRollbackTo) {
      // And released: that brings back the same.
      conns[i].readOnly = conns[i].savedReadOnly;
      conns[i].outdated = conns[i].savedOutdated;
      conns[i].savepoint = false;
    } else if (s == OutRelease) {
      conns[i].readOnly = conns[i].savedReadOnly;
      conns[i].savepoint = false;
    } else if (s == OutEnd) {
      endTxn(i);
    } else if (s == OutQuery) {
      snapshot(i);
      if (conns[i].outdated) outdatedRead(conns[i].snap);
      else read(conns[i].snap, conns[i].since, conns[i].early);
    } else if (s == OutInsertIfAbsent) {
      // INSERT ... WHERE NOT EXISTS: the statement decides on the snapshot. Its commit ends
      // the transaction.
      snapshot(i);
      if (checks("S13")) assert !conns[i].early, "S13 a write is decided on an outdated snapshot";
      if (copies(conns[i].snap) > 0) {
        belief = HasRow;
        endTxn(i);
      } else if (conns[i].since) {
        endTxn(i);
        sendInsert();
      } else {
        endTxn(i);
      }
    } else if (s == OutDeclareWithHold) {
      conns[i].cursor = conns[i].snap;
    } else if (s == OutFetch) {
      read(conns[i].cursor, conns[i].since, true);
    }
  }

  fun snapshot(i: int) {
    if (conns[i].snap >= 0) return;
    conns[i].snap = applied;
    conns[i].early = unsettled;
    if (ruleIs(OutSettles)) unsettled = false;
    if (unsettled && kills > 0 && !leaderUp) reach("R1 a node that has started serves an outdated read with no leader");
  }

  // A client that asked knows that a row it is not shown may exist.
  fun outdatedRead(prefix: int) {
    if (copies(prefix) > 0) {
      if (belief == Unsure) sure = false;
      belief = HasRow;
      return;
    }
    if (belief == Unsure && copies(sizeof(log)) > 0) reach("R2 an outdated read missed a row whose outcome is unknown");
    if (belief == HasRow && sure && copies(sizeof(log)) > 0) reach("R3 an outdated read missed a commit that had returned success");
    if (belief == Unsure && ruleIs(OutClientWrites)) belief = MayInsert;
  }

  fun read(prefix: int, since: bool, early: bool) {
    if (checks("S14")) assert !early, "S14 a transaction that does not ask reads outdated data";
    if (copies(prefix) > 0) {
      belief = HasRow;
      sure = true;
      return;
    }
    if (belief != Unsure || !since) return;
    if (checks("S14")) {
      assert copies(sizeof(log)) == 0 && !anyInFlight(), "S14 a row not shown is there or can still be written";
    }
    reach("R5 a transaction that does not ask showed the row absent after its outcome was lost");
    belief = MayInsert;
  }

  fun endTxn(i: int) {
    var session: bool;
    var cursor: int;
    session = conns[i].session;
    cursor = conns[i].cursor;
    conns[i] = closedTxn();
    conns[i].session = session;
    conns[i].cursor = cursor;
  }

  fun sendInsert() {
    inserts = inserts + 1;
    requests[inserts] = InFlight;
    waiting = inserts;
  }

  // A transaction begun before does not prove anything about it.
  fun lostOutcome() {
    var i: int;
    waiting = 0;
    belief = Unsure;
    sure = false;
    foreach (i in keys(conns)) { conns[i].since = false; }
  }

  // ---- Crashes and the operator --------------------------------------------------------

  fun faultsMay() {
    var i: int;
    if (leaderUp) {
      if (crashes < cfg.crashes && inserts > 0) may(OutLeaderCrashes, 0);
    } else {
      may(OutLeaderStarts, 0);
      // The new leader has any part of the log: this node may not have counted.
      while (replacements < cfg.replacements && i <= sizeof(log)) {
        may(OutOperatorPromotes, i);
        i = i + 1;
      }
    }
    if (kills < cfg.kills && inserts > 0) may(OutNodeRestarts, 0);
  }

  fun faultsDo(s: tOutStep, i: int) {
    if (s == OutLeaderCrashes) {
      leaderUp = false;
      crashes = crashes + 1;
      endSessions();
    } else if (s == OutLeaderStarts) {
      leaderUp = true;
    } else if (s == OutNodeRestarts) {
      kills = kills + 1;
      nodeStarts();
    } else if (s == OutOperatorPromotes) {
      replacements = replacements + 1;
      if (belief == HasRow && !sure && copies(sizeof(log)) > 0 && copies(i) == 0) {
        reach("R4 an outdated read showed a row that a replacement of the leader drops");
      }
      while (sizeof(log) > i) log -= (sizeof(log) - 1);
      log += (i, 0);
      if (applied > i) applied = i;
      leaderUp = true;
      endSessions();
      nodeStarts();
    }
  }

  // "A node that has just started ... cannot settle it without a leader."
  fun nodeStarts() {
    if (waiting != 0) {
      if (requests[waiting] != InFlight) requests -= (waiting);
      lostOutcome();
    }
    unsettled = true;
    openAll();
  }

  fun endSessions() {
    var i: int;
    foreach (i in keys(requests)) {
      if (requests[i] == InFlight) {
        if (i == waiting) requests[i] = Dead;
        else requests -= (i);
      }
    }
  }

  // ---- Small things --------------------------------------------------------------------

  fun anyInFlight(): bool {
    var i: int;
    foreach (i in keys(requests)) {
      if (requests[i] == InFlight) return true;
    }
    return false;
  }

  fun copies(prefix: int): int {
    var i: int;
    var n: int;
    while (i < prefix) {
      if (log[i] > 0) n = n + 1;
      i = i + 1;
    }
    return n;
  }
}

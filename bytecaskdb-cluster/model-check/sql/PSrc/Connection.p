// SPDX-License-Identifier: MIT
// What a connection must see (bytecaskdb-sql-layer/docs/cluster_design.md, section of
// that name): the node catches up first, a position per connection, and what a new
// connection waits for.
//
// One client of one node uses a pool of connections, one call at a time. It wants one
// row in a table that has no key, so nothing in the engine refuses a second copy of it.
// It may also update or lock a row that another node writes. An INSERT may be refused as
// TooOld, and its autocommit statement then runs it again. The client may lose the
// connection its INSERT runs on: the statement goes on without it.
//
// The package is reduced to what its design promises: an outcome, a position, `here`, a
// catch_up() that settles, a wait() that knows an abandoned history.
//
// How to read it: "What the design says" is the short part. After it come the steps, by
// who takes them: the leader, this node, the client, and crashes with the operator. Each
// group has one function that lists its steps and one that takes them.
//
// S1   what a connection binds against and reads holds every commit of its own that
//      returned success. Two exceptions: the client was told that it is lost, or the
//      node had reached it and did not count in a replacement of the leader ("nobody is
//      told"). A position that wait() calls reached is never one of an abandoned history
// S2   a client that inserts again only after a read has shown the row absent, or after
//      an answer that says the row was not written or is gone, never ends with two rows
// S2c  such a read is conclusive: no INSERT is in the leader's log unseen, and none can
//      still be applied (checked where `conclusive` is set)
// S9   a retry is not refused by a commit that has already refused its connection
// S10  a client is told that a commit is lost only if the last one of that connection
//      that returned success is
// S11  a call is refused only once for one lost commit, and a new connection never
// S12  with no leader, no call is refused because of a commit that wrote nothing
// S15  the first snapshot of a new connection holds every commit that had returned success
//      on this node when its first call began (checked where `conclusive` is set)
// S16  no call of a new connection is refused for a statement that began its commit after
//      the first call of that connection. On a busy node there is always one, so every
//      new connection would be refused
// S17  every call returns, also when the leader stays away, and so do close() and a stop of
//      the server: when no step is left, no call and no statement waits (checked where
//      `away` is set)
// S18  a node that is further behind than the limit is served in the end: once it has
//      reached the first position that the leader gave it since its start or the last
//      Unknown, no call is refused for a later one, nor for one it will never reach
//
// The text names two reads that prove nothing, in proofless(): R21 with R25, and R22. The
// client asks again after one of them, and everything else stays checked. Where `trusts`
// is set it takes them as proof, and S2 fails.
//
// Taken for granted: commit() returns after a time of its own, with 08007 at the latest. A
// wait before a snapshot can run out at any moment, as its limit says (see waitsMayEnd). In
// most rows one does in a run, in others `waits` of them; where the leader stays away every
// one may.
//
// Not modelled: a second replacement, how long anything takes, a request that the
// server has not read when its connection breaks, a third attempt of an autocommit
// statement, a Database that is closed and opened again on a Node that stays open, and that
// "in the server such a wait holds no worker": here nothing ever waits for a free worker.
// Transactions of several statements are in OutdatedReads.p.

enum tConnRule {
  ConnAsWritten,
  // After an Unknown and after a start.
  ConnNodeForgets,            // a node that has just started takes snapshots at once
  ConnNothingAfterUnknown,    // 08007 changes nothing
  ConnOnlyItsOwn,             // 08007 stops the connection that got it, not the node
  ConnLeaderReadsOn,          // a node that leads needs no catch-up after its own Unknown
  ConnJoinsCatchUp,           // a catch_up() begun before the Unknown was returned counts
  ConnRunsAfterFailedCatchUp, // a catch-up that fails lets the node read on
  ConnAsksAgain,              // a position is dropped with the wait for it, and the next call asks
  ConnCancelDropsAsked,       // ... only when a cancel request ended the wait
  ConnKeptForLaterUnknown,    // a position that was kept also serves an Unknown that came after it
  ConnAskedOutlives,          // it also serves the node's next start
  ConnAskedOtherIsLimit,      // OtherHistory for it is a wait that ran out, and it stays
  ConnGoneUnknown,            // an Unknown whose connection is gone changes nothing
  ConnRetriesUnknown,         // an Unknown is retried, or reported, as "nothing written"
  ConnParseDoesNotWait,       // only the snapshot waits
  // The package.
  ConnCatchUpSettlesNothing,  // catch_up() asks for the position only
  ConnCatchUpDoesNotWait,     // catch_up() returns before the node has reached the position
  ConnAsksDegraded,           // a degraded leader answers catch_up()
  ConnWaitIgnoresMarker,      // wait() compares the sequence alone
  // A connection's position.
  ConnForgetsNotHere,         // Committed with here = false leaves nothing
  ConnRefusalLeavesNothing,   // a refusal with here = false leaves nothing
  ConnNotHereIsError,         // Committed with here = false is reported as "nothing written"
  ConnLockLeaves,             // a commit that wrote nothing leaves its position
  ConnCatchUpForPosition,     // a caller's position is dropped when the database is opened again
  ConnOutdatedTakesPosition,  // an outdated read counts as the snapshot that the position is for
  ConnLostIsReached,          // OtherHistory lets the call go on, also for a commit
  ConnLostIsNoLeader,         // OtherHistory is a wait that ran out, and the position stays
  ConnRefusalSaidLost,        // OtherHistory for a refusal is reported as a lost commit
  // What a new connection waits for.
  ConnNewDoesNotWait,         // nothing
  ConnNewNotForRetry,         // the commit that runs, not the next attempt of its statement
  ConnNewAsksBetween,         // only commits that run when it asks, not a statement between two
  ConnNewPositionFirst,       // the position is looked up before the statements have ended
  ConnNewSettlesAtOpen,       // it is settled when the connection is opened
  ConnNewWaitsForLater,       // also statements that begin a commit later
  ConnNewFollowsKept,         // the position the node keeps now, not the one it kept then
  ConnOutdatedEndsNew,        // an outdated read counts as its first snapshot
  // The position the node keeps for new connections.
  ConnKeepsNothing,           // none
  ConnKeepsNotTheGone,        // none of a commit whose connection is gone
  ConnKeepsOnlyTheGone,       // only of such a commit
  ConnKeepsTheLast,           // the last one to return, not the highest
  ConnKeepsForOne,            // the first new connection takes it
  ConnKeepsLock,              // also of a commit that wrote nothing
  ConnKeptOutlives,           // it outlives the node's process
  // What ends a wait before a snapshot. Without a limit is cfg.noLimit.
  ConnCancelDoesNotEndWaits,  // a cancel request does not
  ConnCloseDoesNotEndWaits,   // neither close() nor a stop of the server does
  ConnOnlyCloseEndsWaits      // a stop of the server does not: it calls close() after its statements
}

type tConnConfig = (
  rule: tConnRule,
  deny: string,          // a situation the run must not reach, to show that it does
  conclusive: bool,      // check S2c and S15
  trusts: bool,          // the client takes a read as proof that the text says is none
  // What the client does.
  pool: int,             // connections, all open and in use at the start
  embedded: bool,        // it is in the node's process and keeps its positions over a restart
  inserts: int,          // INSERTs, one row each, with the second attempts
  updates: int,          // UPDATEs of the row another node writes once
  locks: int,            // SELECT ... FOR UPDATE of that row and COMMIT: a plan of guards only
  outdated: int,         // reads that ask for outdated data
  breaks: int,           // it loses its connections with an INSERT running, and opens others
  breaksOne: bool,       // only the connection of that INSERT; the others stay open
  breaksEarly: bool,     // also while no commit of that INSERT runs
  others: int,           // commits of another client of this node
  // What goes wrong.
  leads: bool,           // this node is the leader at first
  // INSERTs refused by the leader and run again. On another node the leader has forgotten
  // old deletes, TooOld. On the leader "a plan keeps the base it was built with", so none
  // of its own is TooOld: there this stands for a Conflict, as with a DDL of the table.
  tooOld: int,
  crashes: int,          // the leader stops and comes back
  throws: int,           // a write of the leader throws: it may come back with resume() or a restart
  restarts: int,         // this node stops and comes back
  replacements: int,     // at most 1: another node becomes the leader
  counts: bool,          // this node counts in the replacement, so the new leader has all it has
  runsOn: bool,          // this node is not restarted in the replacement, against its steps
  reconnects: int,       // it closes a new connection that was refused, and opens another
  waits: int,            // waits that run out, where the leader comes back
  otherWaits: bool,      // so may a catch_up() called by one whom this client does not see
  // For S17. The client then makes at most `calls` calls, 0 for as many as it wants.
  away: bool,            // a leader that has crashed or is degraded stays so
  noLimit: bool,         // a wait has no limit, and its statement no deadline
  closes: bool,          // close() is called, or the server is stopped where not `embedded`
  cancels: bool,         // the client cancels a call that takes too long
  calls: int);

// A configuration in which nothing goes wrong.
fun quiet(rule: tConnRule, deny: string, pool: int, inserts: int): tConnConfig {
  var c: tConnConfig;
  c.rule = rule;
  c.deny = deny;
  c.pool = pool;
  c.inserts = inserts;
  c.counts = true;
  c.waits = 1;
  return c;
}

// A place in the leader's log, at = 0 for none. The epoch stands for the marker.
type tPos = (at: int, epoch: int);
enum tLeft { LeftByCommit, LeftByRefusal, LeftByLock }
// Whether this node has reached a commit, so that nothing is left to wait for.
enum tHeld { NotHeld, HeldAtReturn, HeldLater }
// Why a connection does not wait for the statement of a connection that is gone.
enum tMissed { MissesNothing, WasOpenAlready, HadNotReachedCommit }

type tConn = (
  open: bool,
  must: tPos,            // the position its next snapshot waits for
  left: tLeft,           // what left it
  // A new connection.
  isNew: bool,           // it has taken no snapshot yet
  settled: bool,         // its first call has begun, so what it waits for is settled:
  waitsGone: bool,       //   the statement of the connection that is gone,
  waitsOther: bool,      //   the statement of the other client,
  waitsKept: tPos,       //   and then the position the node kept
  // Only for the properties.
  missed: tMissed,
  owed: tPos,            // S15: the highest commit that had returned success
  acked: tPos,           // S1, S10: its last write that returned success
  ackedInsert: bool,
  held: tHeld,
  refusedAt: int,        // S9: the leader's position after its last refusal
  told: tPos);           // S11: the lost position it was last refused for

enum tCall { CallSelect, CallInsert, CallUpdate, CallLock }
enum tCallPc {
  ConnIdle,
  ConnParse,             // it waits for what its connection must see, to be bound
  ConnExecute,           // the same, for its snapshot
  ConnCommit             // its commit runs
}

enum tConnStep {
  // The leader
  LeaderApplies, LeaderSaysTooOld, AnotherNodeWrites,
  // This node: its loop and its catch-up
  NodeIngests, CatchUpBegins, CatchUpSucceeds, CatchUpOfOtherHistory, OtherCallGivesUp,
  // This node: the waits of the client's call, and the reply to its commit
  PositionReached, PositionOfOtherHistory, WaitRunsOut, CallIsBound, SnapshotIsTaken,
  RepliesCommitted, RepliesRefused, RepliesNotApplied, RepliesUnknown,
  // This node: statements whose client does not wait here
  GoneCommitReturns, GoneCommitUnknown, GoneStatementRunsAgain, GoneStatementFails,
  OtherClientCommits, OtherClientReturns,
  // The client
  ClientSelects, ClientInserts, ClientUpdates, ClientLocks, ClientReadsOutdated,
  ClientLosesConnection, ClientOpensConnection, ClientReconnects, ClientCancels,
  // Crashes and the operator
  LeaderCrashes, LeaderStarts, LeaderWriteThrows, LeaderResumes, NodeRestarts,
  OperatorPromotesOther, OperatorPromotesThisNode, OperatorCloses
}

machine Connection {
  var cfg: tConnConfig;
  // The steps that may come next. Empty between two steps.
  var next: seq[(tConnStep, int)];

  // The leader. Its log holds the number of the request that wrote each entry: 1 to 9
  // for an INSERT, from 11 for an UPDATE, 0 for a write of another node to that row, -2
  // for one of the other client, -1 for the marker of a promoted node. A lock is a request
  // from 21 and writes no entry.
  var log: seq[int];
  var epoch: int;        // the history it writes,
  var common: int;       // and the entries that one has in common with the one before
  var leaderUp: bool;
  var degraded: bool;

  // The plans sent and not yet done with.
  var requests: map[int, tRequest];

  // The client, its connections, and its call on connection `via`.
  var belief: tBelief;
  var conns: map[int, tConn];
  var via: int;
  var call: tCall;
  var pc: tCallPc;
  var again: bool;       // its INSERT was refused and is run again
  var current: int;      // the request its commit() waits for, 0 for none
  var at: int;           // where that was applied, or the leader's position once refused
  var remembered: bool;  // whether the leader still has its outcome in memory
  var base: int;         // what the snapshot of its UPDATE or lock held

  // The INSERT statement of a connection that is gone. While its commit runs, `closed` is
  // the request. Between two attempts, or before the first, `gone` is set.
  var closed: int;
  var closedAt: int;
  var closedRemembered: bool;
  var gone: bool;
  var goneSent: bool;    // it has reached a commit
  var goneMust: tPos;    // what its next snapshot waits for
  var goneAt: int;       // where it was committed, until this node has reached that

  // The other client of this node: a statement of it whose commit runs.
  var otherRuns: bool;

  // This node.
  var applied: int;      // the entries it has ingested
  var leads: bool;
  var unsettled: bool;   // no catch_up() begun since its start and the last Unknown has succeeded
  var doubtOf: int;      // the connection that Unknown went to, 0 for a start
  var asked: tPos;       // the position that the leader gave it for that. It waits for it,
  var asking: bool;      // in a catch_up() that runs, or keeps it for the next call
  var askedByOther: bool; // that catch_up() was called by one whom this client does not see
  var stale: bool;       // a commit has returned Unknown since it began
  var refusedNew: tPos;  // R31: the first one that a new connection was refused for
  var refusedFor: tPos;  // S18: the first one that a call was refused for since that Unknown
  var kept: tPos;        // the position it keeps for new connections
  var returned: tPos;    // the highest commit that has returned success and that it has not reached

  var closing: bool;     // close() has been called, or the server is stopping
  var cancelled: bool;   // the call that waits has been cancelled

  // How often each thing has happened.
  var calls: int;
  var inserts: int;
  var updates: int;
  var locks: int;
  var reads: int;
  var outdated: int;
  var breaks: int;
  var reconnects: int;
  var others: int;
  var foreign: int;
  var refusals: int;
  var extraAsks: int;
  var failures: int;
  var crashes: int;
  var throws: int;
  var restarts: int;

  start state Run {
    entry (c: tConnConfig) {
      cfg = c;
      leaderUp = true;
      leads = cfg.leads;
      via = 1;
      openPool(cfg.reconnects > 0 && cfg.breaks == 0);
      send this, eStep;
    }

    on eStep do {
      var s: (tConnStep, int);
      leaderMay();
      nodeMay();
      clientMay();
      faultsMay();
      if (sizeof(next) == 0) {
        // Elsewhere only `waits` waits of a run may run out, so one more can be left.
        assert !cfg.away || pc == ConnIdle, "S17 a call never returns";
        assert !cfg.away || (closed == 0 && !gone && !otherRuns), "S17 a statement never ends";
        return;
      }
      s = choose(next);
      next = default(seq[(tConnStep, int)]);
      leaderDoes(s.0, s.1);
      nodeDoes(s.0, s.1);
      clientDoes(s.0, s.1);
      faultsDo(s.0, s.1);
      whatIsReachedIsForgotten();
      print format("step {0} {1} | log {2} here {3} asked {4} kept {5} | client {6} {7} on {8}",
          s.0, s.1, log, applied, asked, kept, belief, pc, via);
      send this, eStep;
    }
  }

  fun may(s: tConnStep, i: int) { next += (sizeof(next), (s, i)); }
  fun ruleIs(r: tConnRule): bool { return cfg.rule == r; }
  fun reach(what: string) { assert cfg.deny != what, what; }
  // Nothing goes wrong before the client has done something.
  fun started(): bool { return inserts + updates + locks > 0; }
  fun healthy(): bool { return leaderUp && !degraded; }

  // ---- What the design says ------------------------------------------------------------

  // "No transaction or statement takes a new snapshot on it, on any connection, before a
  // catch_up() begun since has succeeded."
  fun mustCatchUp(c: int): bool {
    return unsettled && (!ruleIs(ConnOnlyItsOwn) || doubtOf == 0 || doubtOf == c);
  }

  // "If it ends early, by its time or by a cancel request, after the leader has answered,
  // the node keeps the position, and the next one waits for that." It waits as the
  // catch_up() did, so only `asking` changes.
  // `answered` is false when that call ended before the leader's answer had come.
  fun catchUpEnds(answered: bool) {
    asking = false;
    askedByOther = false;
    // "It does not count for an Unknown returned after that catch_up() began."
    if (!answered || stale || ruleIs(ConnAsksAgain)) asked = default(tPos);
    stale = false;
  }

  // Whether this node has a position to reach, and need not ask the leader.
  fun hasAsked(): bool { return asking || asked.at > 0; }

  // "A reply with here = false, Committed or a refusal, leaves its position."
  fun leavesPosition(c: int, position: int, by: tLeft) {
    conns[c].must = (at = position, epoch = epoch);
    conns[c].left = by;
  }

  // "The node keeps the highest such position until it has reached it, also when the
  // connection that left it is gone."
  fun nodeKeeps(position: int) {
    if (ruleIs(ConnKeepsNothing)) return;
    if (position < kept.at && !ruleIs(ConnKeepsTheLast)) return;
    kept = (at = position, epoch = epoch);
  }

  // "A new connection, before its first snapshot, waits for every statement of the node
  // whose commit is running, or was refused and is run again, to end. Those that begin a
  // commit later do not hold it back." So this is settled once, as its first call begins,
  // and stays if that call is refused.
  fun settleWhatItWaitsFor(c: int) {
    if (!conns[c].isNew || conns[c].settled) return;
    conns[c].settled = true;
    conns[c].waitsGone = goneStatementCommits();
    if (ruleIs(ConnNewAsksBetween)) conns[c].waitsGone = closed != 0;
    conns[c].waitsOther = otherRuns;
    if (gone && !goneSent) conns[c].missed = HadNotReachedCommit;
    if (ruleIs(ConnNewPositionFirst)) conns[c].waitsKept = kept;
    if (!conns[c].waitsGone && !conns[c].waitsOther) statementsHaveEnded(c);
  }

  // "Then it waits for the position of every commit that wrote something, has returned with
  // here = false and that the node has not reached."
  fun statementsHaveEnded(c: int) {
    if (!ruleIs(ConnNewPositionFirst)) conns[c].waitsKept = kept;
    conns[c].owed = returned;
    if (ruleIs(ConnKeepsForOne)) kept = default(tPos);
  }

  fun goneStatementCommits(): bool { return closed != 0 || (gone && goneSent); }

  fun waitsForStatement(c: int): bool {
    if (!conns[c].isNew) return false;
    if (ruleIs(ConnNewWaitsForLater)) return goneStatementCommits() || otherRuns;
    return conns[c].waitsGone || conns[c].waitsOther;
  }

  fun waitsForKept(c: int): tPos {
    if (ruleIs(ConnNewFollowsKept) && conns[c].isNew) return kept;
    return conns[c].waitsKept;
  }

  // "How long these waits may take is a DatabaseOptions value too, on by default ... An
  // earlier deadline ends them, and so do a cancel request, close(), and a stop of the
  // server, which calls close() only after its statements have returned."
  fun waitsMayEnd(): bool {
    if (closing && !ruleIs(ConnCloseDoesNotEndWaits) && (cfg.embedded || !ruleIs(ConnOnlyCloseEndsWaits))) return true;
    return !cfg.noLimit;
  }

  // "Two cases are not covered." This is the least of each that S2c needs: the read is on a
  // connection that did not wait for the statement, and the statement still runs, or has
  // committed and the node has not reached it.
  fun proofless(c: int): bool {
    if (conns[c].missed == MissesNothing) return false;
    if (conns[c].missed == WasOpenAlready) {
      reach("R22 a connection that was open already does not wait for a commit whose connection is gone");
    } else if (goneAt > 0) {
      reach("R25 a statement that had not reached its commit when its connection broke commits before the read, and is not shown");
    } else {
      reach("R21 a statement that had not reached its commit when its connection broke may commit after the read");
    }
    return true;
  }

  // What nobody waits for any more is dropped after each step.
  fun whatIsReachedIsForgotten() {
    var c: int;
    if (reached(kept)) kept = default(tPos);
    if (reached(returned)) returned = default(tPos);
    if (applied >= goneAt) goneAt = 0;
    if (pc != ConnExecute) again = false;
    if (pc != ConnParse && pc != ConnExecute) cancelled = false;
    // catch_up() has the time of the call it was made for. Another that waits goes on.
    if (asking && !askedByOther && !somebodyNeedsIt()) catchUpEnds(true);
    foreach (c in keys(conns)) {
      if (conns[c].waitsGone && (!goneStatementCommits() || (ruleIs(ConnNewNotForRetry) && closed == 0))) {
        conns[c].waitsGone = false;
        if (!conns[c].waitsOther) statementsHaveEnded(c);
      }
      if (conns[c].waitsOther && !otherRuns) {
        conns[c].waitsOther = false;
        if (!conns[c].waitsGone) statementsHaveEnded(c);
      }
      if (reached(conns[c].waitsKept)) conns[c].waitsKept = default(tPos);
      if (reached(conns[c].owed)) conns[c].owed = default(tPos);
      if (closed == 0 && !gone && goneAt == 0) conns[c].missed = MissesNothing;
    }
  }

  // ---- The leader ----------------------------------------------------------------------

  fun leaderMay() {
    var i: int;
    if (!healthy()) return;
    foreach (i in keys(requests)) {
      if (requests[i] == InFlight) {
        may(LeaderApplies, i);
        if (refusals < cfg.tooOld && i < 10) may(LeaderSaysTooOld, i);
      }
    }
    if (foreign < 1 && started() && cfg.updates + cfg.locks > 0) {
      may(AnotherNodeWrites, 0);
      // Only a commit that wrote nothing can meet a write that is not its cause.
      if (cfg.locks > 0) may(AnotherNodeWrites, -2);
    }
  }

  fun leaderDoes(s: tConnStep, i: int) {
    if (s == LeaderApplies) {
      // An INSERT has a new row id and meets nobody. An UPDATE or a lock may.
      if (i > 10 && writtenSince(base, sizeof(log))) {
        assert i != current || !writtenSince(base, conns[via].refusedAt), "S9 refused again by the same commit";
        answered(i, Refused);
      } else {
        if (i < 20) append(i);
        answered(i, Applied);
        if (i > 1 && i < 10) reach("R3 an INSERT after the first one wrote the row");
      }
    } else if (s == LeaderSaysTooOld) {
      refusals = refusals + 1;
      answered(i, Refused);
    } else if (s == AnotherNodeWrites) {
      foreign = foreign + 1;
      append(i);
    }
  }

  fun append(what: int) {
    log += (sizeof(log), what);
    if (leads) applied = sizeof(log);
    assert copies(sizeof(log)) <= 1, "S2 the table holds both rows";
  }

  fun answered(i: int, outcome: tRequest) {
    if (i == current) at = sizeof(log);
    else if (i == closed) closedAt = sizeof(log);
    if (i == current || i == closed) requests[i] = outcome;
    else requests -= (i);
  }

  // ---- This node -----------------------------------------------------------------------

  fun nodeMay() {
    if (leaderUp && applied < sizeof(log)) may(NodeIngests, 0);
    // "The first one that needs a snapshot calls it, and the others wait for that call."
    // One more is begun by a call that this client does not see.
    if (!hasAsked() && leaderUp && (!degraded || ruleIs(ConnAsksDegraded)) &&
        (somebodyNeedsIt() || (extraAsks < 1 && started()))) {
      may(CatchUpBegins, 0);
    }
    if (asking || (asked.at > 0 && somebodyNeedsIt())) {
      if (otherHistory(asked)) {
        if (!ruleIs(ConnAskedOtherIsLimit)) may(CatchUpOfOtherHistory, 0);
      } else if (applied >= asked.at || ruleIs(ConnCatchUpDoesNotWait)) {
        may(CatchUpSucceeds, 0);
      }
    }
    if (cfg.otherWaits && asking && askedByOther && applied < asked.at) may(OtherCallGivesUp, 0);
    if (pc == ConnParse || pc == ConnExecute) callMay();
    if (pc == ConnCommit) replyMay();
    otherStatementsMay();
  }

  // The wait for its position has ended by itself, with Reached or OtherHistory.
  fun askedIsAnswered(): bool {
    if (!hasAsked() || stale) return false;
    if (otherHistory(asked)) return !ruleIs(ConnAskedOtherIsLimit);
    return applied >= asked.at;
  }

  fun somebodyNeedsIt(): bool { return unsettled && (pc == ConnParse || pc == ConnExecute || gone); }

  // "These are met before anything is bound ... and before a snapshot is pinned."
  fun callMay() {
    if (ruleIs(ConnParseDoesNotWait) && pc == ConnParse) {
      may(CallIsBound, 0);
    } else if (mustCatchUp(via)) {
      if (waitMayRunOut() && !askedIsAnswered()) {
        may(WaitRunsOut, 0);
        // The same before the leader's answer has come.
        if (asking && !askedByOther) may(WaitRunsOut, 1);
      }
    } else if (waitsForStatement(via)) {
      if (waitMayRunOut()) may(WaitRunsOut, 0);
    } else if (conns[via].must.at > 0) {
      if (otherHistory(conns[via].must)) may(PositionOfOtherHistory, 0);
      else if (applied >= conns[via].must.at) may(PositionReached, 0);
      else if (waitMayRunOut()) may(WaitRunsOut, 0);
    } else if (waitsForKept(via).at > 0) {
      if (otherHistory(waitsForKept(via))) may(PositionOfOtherHistory, 0);
      else if (waitMayRunOut()) may(WaitRunsOut, 0);
    } else if (pc == ConnParse) {
      may(CallIsBound, 0);
    } else {
      may(SnapshotIsTaken, 0);
    }
  }

  // Some waits of a run do, or every one where the leader stays away.
  fun waitMayRunOut(): bool {
    if (cancelled && !ruleIs(ConnCancelDoesNotEndWaits)) return true;
    return waitsMayEnd() && (failures < cfg.waits || cfg.away || closing);
  }

  fun replyMay() {
    if (requests[current] == Applied && remembered) may(RepliesCommitted, 0);
    if (requests[current] == Refused && remembered) may(RepliesRefused, 0);
    // The leader is degraded, the request came to a session that had ended, or SETTLE
    // found that it never arrived: it is refused if it does.
    if ((requests[current] == InFlight || requests[current] == Dead) && leaderUp) may(RepliesNotApplied, 0);
    if (mayBeUnknown(current, remembered)) may(RepliesUnknown, 0);
  }

  // On the leader itself only a write that threw is Unknown.
  fun mayBeUnknown(i: int, known: bool): bool { return !leads || requests[i] == Thrown || !known; }

  fun otherStatementsMay() {
    var waits: bool;
    if (closed != 0) {
      if (requests[closed] == InFlight || requests[closed] == Dead) {
        if (leaderUp) may(GoneCommitReturns, 0);
      } else if (requests[closed] != Thrown && closedRemembered) {
        may(GoneCommitReturns, 0);
      }
      if (mayBeUnknown(closed, closedRemembered)) may(GoneCommitUnknown, 0);
    }
    if (gone) {
      waits = unsettled || applied < goneMust.at;
      if (!waits && inserts < cfg.inserts) may(GoneStatementRunsAgain, 0);
      if (!waits || waitsMayEnd()) may(GoneStatementFails, 0);
    }
    if (others < cfg.others && started() && !otherRuns && !closing) may(OtherClientCommits, 0);
    if (otherRuns) may(OtherClientReturns, 0);
  }

  fun nodeDoes(s: tConnStep, i: int) {
    if (s == NodeIngests) {
      applied = applied + 1;
    } else if (s == CatchUpBegins) {
      catchUpBegins();
    } else if (s == CatchUpSucceeds) {
      if (!asking) reach("R28 a call was served once the node had reached the position it had kept");
      // "A catch_up() that was already running when commit() returned does not count."
      if (!stale || ruleIs(ConnJoinsCatchUp)) unsettled = false;
      if (!unsettled) doubtOf = 0;
      if (!unsettled) refusedFor = default(tPos);
      catchUpEnds(false);
    } else if (s == CatchUpOfOtherHistory) {
      // "If the catch-up left it, the node asks again."
      reach("R30 the leader was replaced, and the node asks again");
      refusedFor = default(tPos);
      catchUpEnds(false);
    } else if (s == OtherCallGivesUp) {
      catchUpEnds(true);
    } else if (s == PositionReached) {
      reach("R4 a statement waited for its connection's commit");
      assert !lost(conns[via].must), "S1 a position of an abandoned history was taken as reached";
      if (conns[via].left == LeftByCommit) conns[via].held = HeldLater;
      dropPosition(via);
    } else if (s == PositionOfOtherHistory) {
      positionIsLost();
    } else if (s == WaitRunsOut) {
      waitRunsOut(i == 0);
    } else if (s == CallIsBound) {
      // The catalog is in the engine: what a statement binds against is as new as what the
      // node has ingested (Catalog.p checks that part).
      holdsItsOwn("S1 its own commit is not in what it is bound against");
      pc = ConnExecute;
    } else if (s == SnapshotIsTaken) {
      holdsItsOwn("S1 its own commit is not in its snapshot");
      assert !cfg.conclusive || conns[via].owed.at == 0, "S15 a new connection reads without a commit that had returned";
      conns[via].isNew = false;
      conns[via].settled = false;
      if (call == CallSelect) read();
      else sendPlan();
    } else if (s == RepliesCommitted) {
      committed();
    } else if (s == RepliesRefused) {
      refused();
    } else if (s == RepliesNotApplied) {
      commitIsDone();
    } else if (s == RepliesUnknown) {
      unknown();
    } else if (s == GoneCommitReturns) {
      goneCommitReturns();
    } else if (s == GoneCommitUnknown) {
      letGo(closed);
      closed = 0;
      closedAt = 0;
      closedRemembered = false;
      if (!ruleIs(ConnGoneUnknown)) nodeMustCatchUp();
    } else if (s == GoneStatementRunsAgain) {
      goneStatementSends();
    } else if (s == GoneStatementFails) {
      // A wait ran out, or its attempts are used up.
      goneStatementEnds();
    } else if (s == OtherClientCommits) {
      others = others + 1;
      otherRuns = true;
    } else if (s == OtherClientReturns) {
      otherRuns = false;
      if (!healthy()) return;
      append(-2);
      returnsSuccess(sizeof(log), false);
    }
  }

  // "settle first every request whose commit() has returned Unknown, and no other", then
  // ask the leader where it is.
  fun catchUpBegins() {
    var i: int;
    if (!unsettled) extraAsks = extraAsks + 1;
    asking = true;
    askedByOther = !somebodyNeedsIt();
    asked = (at = sizeof(log), epoch = epoch);
    if (ruleIs(ConnCatchUpSettlesNothing)) return;
    foreach (i in keys(requests)) {
      if (requests[i] == InFlight && i != current && i != closed) requests -= (i);
    }
  }

  // "If a wait runs out, the call is refused with an error of class 57." A deadline, a cancel
  // request, close() and a stop end it in the same way.
  fun waitRunsOut(answered: bool) {
    if (failures < cfg.waits) failures = failures + 1;
    if (mustCatchUp(via)) {
      if (!answered) catchUpEnds(false);
      if (hasAsked() && !stale) {
        assert !otherHistory(asked), "S18 refused for a position that the node will never reach";
        assert refusedFor.at == 0 || applied < refusedFor.at, "S18 refused for a later position, and the node has reached the first";
        if (refusedFor.at == 0) refusedFor = asked;
      }
      if (cancelled && ruleIs(ConnCancelDropsAsked)) catchUpEnds(false);
      reach("R5 a call was refused because its catch_up() failed");
      if (doubtOf != 0 && doubtOf != via) reach("R14 a connection was refused a read for another's 08007");
      if (ruleIs(ConnRunsAfterFailedCatchUp)) {
        unsettled = false;
        return;
      }
    } else if (waitsForStatement(via)) {
      reach("R26 a new connection was refused a read while a commit of another runs");
      if (healthy() && gone) reach("R27 a new connection was refused a read while a refused statement is run again, with a healthy leader");
      assert conns[via].waitsGone || conns[via].waitsOther, "S16 refused for a statement that began its commit later";
    } else if (conns[via].must.at > 0) {
      assert leaderUp || conns[via].left != LeftByLock, "S12 a call refused for a commit that wrote nothing";
      if (!leaderUp && conns[via].left == LeftByRefusal) {
        reach("R20 a call was refused because what refused its commit had not come and no leader could send it");
      } else if (!leaderUp) {
        reach("R6 a call was refused because its own commit had not come and no leader could send it");
      }
    } else {
      // The position is above the highest commit that had returned success. It is one that
      // did so since, or one that wrote nothing.
      if (waitsForKept(via).at > conns[via].owed.at) {
        assert waitsForKept(via).at > returned.at, "S16 refused for a commit that returned later";
        assert leaderUp, "S12 a call refused for a commit that wrote nothing";
      }
      if (cfg.reconnects > 0) {
        if (reached(refusedNew) && refusedNew.at > 0) reach("R31 a client that opens a connection for each call is refused again, for a later commit, though the node has reached the first");
        if (refusedNew.at == 0) refusedNew = waitsForKept(via);
      }
      if (!leaderUp) reach("R19 a new connection was refused a read for another's commit that had returned");
    }
    pc = ConnIdle;
  }

  // "If the wait for a position answers OtherHistory, the leader was replaced, and the
  // position is dropped."
  fun positionIsLost() {
    var c: tConn;
    c = conns[via];
    assert c.must.at > 0, "S11 a new connection is refused for a commit that is lost";
    if (c.left == LeftByRefusal && !ruleIs(ConnRefusalSaidLost)) {
      // "If a refusal left it, the call goes on."
      reach("R15 the position of a refusal was dropped after a replacement");
      dropPosition(via);
      return;
    }
    if (ruleIs(ConnLostIsReached)) {
      dropPosition(via);
      return;
    }
    // "If a commit left it, that commit is gone ... the call is refused once, with 58000."
    pc = ConnIdle;
    assert c.told != c.must, "S11 refused again for the same lost commit";
    conns[via].told = c.must;
    if (ruleIs(ConnLostIsNoLeader)) return;
    assert c.acked.at > 0 && lost(c.acked), "S10 told that a commit is lost, which is not";
    reach("R9 a client was told that its commit is lost");
    if (c.ackedInsert) belief = MayInsert;
    forgetAcked(via);
    dropPosition(via);
  }

  fun sendPlan() {
    if (call == CallInsert) {
      inserts = inserts + 1;
      current = inserts;
    } else if (call == CallUpdate) {
      updates = updates + 1;
      current = 10 + updates;
      base = applied;
    } else {
      locks = locks + 1;
      current = 20 + locks;
      base = applied;
    }
    if (!healthy()) {
      // NotApplied: no leader to reach, or a degraded one.
      current = 0;
      base = 0;
      pc = ConnIdle;
      return;
    }
    requests[current] = InFlight;
    remembered = true;
    pc = ConnCommit;
  }

  fun committed() {
    var inTheLog: bool;
    inTheLog = call != CallLock;
    if (!inTheLog && applied < at) {
      // "A commit that wrote nothing leaves nothing."
      reach("R16 a commit that wrote nothing returned with here = false");
      if (ruleIs(ConnLockLeaves)) leavesPosition(via, at, LeftByLock);
      if (ruleIs(ConnKeepsLock)) nodeKeeps(at);
    }
    if (inTheLog && applied < at && ruleIs(ConnNotHereIsError)) {
      commitIsDone();
      return;
    }
    if (call == CallInsert) belief = HasRow;
    if (inTheLog) {
      conns[via].acked = (at = at, epoch = epoch);
      conns[via].ackedInsert = call == CallInsert;
      conns[via].held = NotHeld;
      if (applied >= at) conns[via].held = HeldAtReturn;
      if (applied < at && !ruleIs(ConnForgetsNotHere)) leavesPosition(via, at, LeftByCommit);
      returnsSuccess(at, false);
    }
    commitIsDone();
  }

  // A commit that wrote something has returned success on this node.
  fun returnsSuccess(position: int, connectionGone: bool) {
    if (applied >= position) return;
    if (position > returned.at) returned = (at = position, epoch = epoch);
    if (ruleIs(ConnKeepsNotTheGone) && connectionGone) return;
    if (ruleIs(ConnKeepsOnlyTheGone) && !connectionGone) return;
    nodeKeeps(position);
  }

  // Conflict or TooOld is "a conflict: retried in autocommit, else 40001."
  fun refused() {
    conns[via].refusedAt = at;
    if (applied < at) {
      reach("R7 a refusal was reported before the node held what caused it");
      if (!ruleIs(ConnRefusalLeavesNothing)) leavesPosition(via, at, LeftByRefusal);
    }
    commitIsDone();
    if (call == CallInsert && inserts < cfg.inserts) {
      again = true;
      pc = ConnExecute;
    }
  }

  fun unknown() {
    if (requests[current] == Applied) reach("R1 08007 for a write that is in the log");
    if (requests[current] == InFlight) reach("R2 08007 while the request is still on its way");
    if (requests[current] == Thrown && leads) reach("R17 08007 for a write of the leader itself that threw");
    letGo(current);
    noCommitRuns();
    if (ruleIs(ConnRetriesUnknown)) return;
    if (call == CallInsert) belief = Unsure;
    nodeMustCatchUp();
  }

  fun nodeMustCatchUp() {
    refusedFor = default(tPos);
    if (asking) {
      stale = true;
    } else if (asked.at > 0) {
      reach("R29 a commit returned Unknown after the leader was asked, and the position kept is dropped");
      if (!ruleIs(ConnKeptForLaterUnknown)) asked = default(tPos);
    }
    if (ruleIs(ConnNothingAfterUnknown) || (ruleIs(ConnLeaderReadsOn) && leads)) return;
    doubtOf = via;
    unsettled = true;
  }

  // The commit has returned, and its request can no longer be applied.
  fun commitIsDone() {
    requests -= (current);
    noCommitRuns();
  }

  fun noCommitRuns() {
    current = 0;
    at = 0;
    remembered = false;
    base = 0;
    pc = ConnIdle;
  }

  // The commit() of a connection that is gone returns, with an outcome.
  fun goneCommitReturns() {
    if (requests[closed] == Applied) {
      reach("R11 a commit returned success after its connection was gone");
      returnsSuccess(closedAt, true);
      if (applied < closedAt) goneAt = closedAt;
    } else if (requests[closed] == Refused) {
      gone = true;
      goneSent = true;
      if (applied < closedAt) goneMust = (at = closedAt, epoch = epoch);
    }
    requests -= (closed);
    closed = 0;
    closedAt = 0;
    closedRemembered = false;
  }

  // The statement of a connection that is gone takes its snapshot and sends its plan.
  fun goneStatementSends() {
    if (goneSent) reach("R23 the statement of a connection that is gone runs its INSERT again");
    goneStatementEnds();
    // NotApplied otherwise.
    if (!healthy()) return;
    inserts = inserts + 1;
    closed = inserts;
    requests[closed] = InFlight;
    closedRemembered = true;
  }

  fun goneStatementEnds() {
    gone = false;
    goneSent = false;
    goneMust = default(tPos);
  }

  // ---- The client ----------------------------------------------------------------------

  fun clientMay() {
    var c: int;
    if (closing) return;
    if (breaks < cfg.breaks && call == CallInsert && closed == 0 && !gone &&
        (pc == ConnCommit || (cfg.breaksEarly && pc != ConnIdle))) {
      may(ClientLosesConnection, 0);
    }
    if (cfg.cancels && !cancelled && (pc == ConnParse || pc == ConnExecute)) may(ClientCancels, 0);
    if (pc != ConnIdle) return;
    foreach (c in keys(conns)) {
      if (!conns[c].open) {
        may(ClientOpensConnection, c);
      } else if (conns[c].isNew && refusedNew.at > 0 && reconnects < cfg.reconnects) {
        may(ClientReconnects, c);
      } else if ((started() || c == 1) && (cfg.calls == 0 || calls < cfg.calls)) {
        if (belief == MayInsert && inserts < cfg.inserts) may(ClientInserts, c);
        if (belief != Unsure && updates < cfg.updates) may(ClientUpdates, c);
        if (belief != Unsure && locks < cfg.locks) may(ClientLocks, c);
        // A client that does not know reads; one that has its row may read once more.
        if (belief == Unsure || (belief == HasRow && reads < 1)) may(ClientSelects, c);
        if (outdated < cfg.outdated && outdatedReadTells(c)) may(ClientReadsOutdated, c);
      }
    }
  }

  // One that shows no row changes nothing for a client that knows what it asked for.
  fun outdatedReadTells(c: int): bool {
    return (belief == Unsure && copies(applied) > 0) || (ruleIs(ConnOutdatedEndsNew) && conns[c].isNew) ||
        (ruleIs(ConnOutdatedTakesPosition) && conns[c].must.at > 0);
  }

  fun clientDoes(s: tConnStep, c: int) {
    if (s == ClientSelects) {
      if (belief == HasRow) reads = reads + 1;
      callBegins(CallSelect, c);
    } else if (s == ClientInserts) {
      callBegins(CallInsert, c);
    } else if (s == ClientUpdates) {
      callBegins(CallUpdate, c);
    } else if (s == ClientLocks) {
      callBegins(CallLock, c);
    } else if (s == ClientReadsOutdated) {
      // "The transaction waits for nothing, and leaves what the connection must wait for, as
      // a new one too, to the next snapshot that does not ask."
      outdated = outdated + 1;
      if (belief == Unsure && copies(applied) > 0) belief = HasRow;
      if (ruleIs(ConnOutdatedTakesPosition)) dropPosition(c);
      if (ruleIs(ConnOutdatedEndsNew)) conns[c].isNew = false;
    } else if (s == ClientLosesConnection) {
      clientLosesConnection();
    } else if (s == ClientReconnects) {
      reconnects = reconnects + 1;
      conns[c] = default(tConn);
      conns[c].open = true;
      conns[c].isNew = true;
    } else if (s == ClientCancels) {
      cancelled = true;
    } else if (s == ClientOpensConnection) {
      if (closed == 0 && !gone) reach("R12 a client came back after the statement it did not hear of had ended");
      conns[c] = default(tConn);
      conns[c].open = true;
      conns[c].isNew = !ruleIs(ConnNewDoesNotWait);
      if (ruleIs(ConnNewSettlesAtOpen)) settleWhatItWaitsFor(c);
    }
  }

  fun callBegins(what: tCall, c: int) {
    call = what;
    via = c;
    pc = ConnParse;
    if (cfg.calls > 0) calls = calls + 1;
    settleWhatItWaitsFor(c);
    // S15 is about what had returned by now, whatever the mutant settles before.
    if (ruleIs(ConnNewSettlesAtOpen) && conns[c].isNew) conns[c].owed = returned;
  }

  // Its network fails, or its process. The statement goes on.
  fun clientLosesConnection() {
    var c: int;
    breaks = breaks + 1;
    if (pc == ConnCommit) {
      closed = current;
      closedAt = at;
      closedRemembered = remembered;
    } else {
      gone = true;
      goneSent = again;
      goneMust = conns[via].must;
      if (conns[via].waitsKept.at > goneMust.at) goneMust = conns[via].waitsKept;
    }
    noCommitRuns();
    belief = Unsure;
    foreach (c in keys(conns)) {
      if (c == via || !cfg.breaksOne) conns[c] = default(tConn);
      // One that has not been used is as good as a new one.
      else if (!conns[c].isNew || conns[c].settled) conns[c].missed = WasOpenAlready;
    }
  }

  // What the read shows a client that does not know whether its row is there.
  fun read() {
    var i: int;
    pc = ConnIdle;
    if (belief == HasRow) {
      if (copies(applied) == 0) reach("R10 a row whose INSERT returned success is gone, and nothing told its client");
      return;
    }
    if (copies(applied) > 0) {
      belief = HasRow;
      return;
    }
    if (proofless(via) && !cfg.trusts) return;
    if (cfg.conclusive) {
      assert copies(sizeof(log)) == 0, "S2c a read shows no row, and the leader holds it";
      foreach (i in keys(requests)) {
        assert i > 10 || (requests[i] != InFlight && requests[i] != Thrown), "S2c a read shows no row, and one can still be written";
      }
    }
    belief = MayInsert;
  }

  // ---- Crashes and the operator --------------------------------------------------------

  fun faultsMay() {
    var i: int;
    if (leaderUp) {
      if (crashes < cfg.crashes && started() && !leads) may(LeaderCrashes, 0);
      if (degraded) {
        if (!cfg.away) may(LeaderResumes, 0);
        if (!cfg.away) may(LeaderResumes, 1);
      } else if (throws < cfg.throws) {
        foreach (i in keys(requests)) {
          if (requests[i] == InFlight && i < 20) may(LeaderWriteThrows, i);
        }
      }
    } else if (!cfg.away) {
      may(LeaderStarts, 0);
      if (degraded) may(LeaderStarts, 1);
    }
    if (cfg.closes && !closing && started()) may(OperatorCloses, 0);
    if (restarts < cfg.restarts && started()) {
      may(NodeRestarts, 0);
      if (leads && degraded) may(NodeRestarts, 1);
    }
    if (epoch < cfg.replacements && started()) {
      // The operator promotes the best of the nodes that count. It has at least what this
      // one has, if this one counts, and any part of the log after that.
      if (cfg.counts && !leads && !cfg.runsOn) {
        i = applied;
        may(OperatorPromotesThisNode, applied);
      }
      // A node that runs on and holds more would find that it has forked, and close.
      if (cfg.runsOn && i < applied) i = applied;
      while (i <= sizeof(log)) {
        may(OperatorPromotesOther, i);
        i = i + 1;
      }
    }
  }

  // For a write that threw, i says whether it is in the file.
  fun faultsDo(s: tConnStep, i: int) {
    if (s == LeaderCrashes) {
      leaderUp = false;
      crashes = crashes + 1;
      endSessions();
    } else if (s == LeaderStarts) {
      leaderUp = true;
      settleThrown(i == 1);
    } else if (s == LeaderWriteThrows) {
      throws = throws + 1;
      degraded = true;
      requests[i] = Thrown;
    } else if (s == LeaderResumes) {
      settleThrown(i == 1);
    } else if (s == NodeRestarts) {
      restarts = restarts + 1;
      if (leads) endSessions();
      if (leads) settleThrown(i == 1);
      nodeStarts();
    } else if (s == OperatorPromotesOther || s == OperatorPromotesThisNode) {
      promote(i, s == OperatorPromotesThisNode);
    } else if (s == OperatorCloses) {
      // No new call begins. It returns when none is left.
      closing = true;
    }
  }

  // The new leader has the first `first` entries. "Start every node with the new leader."
  fun promote(first: int, self: bool) {
    var c: int;
    settleThrown(false);
    while (sizeof(log) > first) log -= (sizeof(log) - 1);
    leads = self;
    // A node that held more has forked, and is copied again.
    if (applied > first) applied = first;
    append(-1);
    epoch = epoch + 1;
    common = first;
    leaderUp = true;
    foreach (c in keys(conns)) {
      if (conns[c].refusedAt > first) conns[c].refusedAt = first;
    }
    endSessions();
    if (!cfg.runsOn) nodeStarts();
  }

  // The node has kept what it ingested, and lost what was in its memory. What it sent stays
  // on its way until its next session.
  fun nodeStarts() {
    var c: int;
    if (pc == ConnCommit) {
      if (requests[current] == InFlight) reach("R8 the node stopped with a commit on its way");
      if (call == CallInsert) belief = Unsure;
      letGo(current);
    }
    noCommitRuns();
    if (closed != 0) letGo(closed);
    closed = 0;
    closedAt = 0;
    closedRemembered = false;
    goneStatementEnds();
    goneAt = 0;
    otherRuns = false;
    via = 1;
    asking = false;
    askedByOther = false;
    stale = false;
    if (!ruleIs(ConnAskedOutlives)) asked = default(tPos);
    refusedFor = default(tPos);
    returned = default(tPos);
    // "It ends with the node's process: the catch-up after a start covers it."
    if (!ruleIs(ConnKeptOutlives)) kept = default(tPos);
    unsettled = !ruleIs(ConnNodeForgets);
    doubtOf = 0;
    if (!cfg.embedded) {
      // Nothing is kept where no connection breaks and nobody else commits, so that the
      // pool is new says nothing there.
      openPool(cfg.breaks + cfg.others > 0);
    } else if (ruleIs(ConnCatchUpForPosition)) {
      foreach (c in keys(conns)) { dropPosition(c); }
    }
  }

  fun openPool(isNew: bool) {
    var c: int;
    c = 1;
    while (c <= cfg.pool) {
      conns[c] = default(tConn);
      conns[c].open = true;
      conns[c].isNew = isNew;
      c = c + 1;
    }
  }

  // The leader's memory is gone, with its sessions. "A session the leader does not know, or
  // has ended, gets no new work."
  fun endSessions() {
    var i: int;
    remembered = false;
    closedRemembered = false;
    foreach (i in keys(requests)) {
      if (requests[i] == InFlight) {
        if (i == current || i == closed) requests[i] = Dead;
        else requests -= (i);
      }
    }
  }

  // The leader's resume(), or its next process: the write that threw is there, or is not.
  // Its reply is Unknown all the same.
  fun settleThrown(there: bool) {
    var i: int;
    if (!degraded) return;
    degraded = false;
    foreach (i in keys(requests)) {
      if (requests[i] == Thrown) {
        if (there) append(i);
        if (there) reach("R18 a write that threw came back");
        if (i == current || i == closed) {
          requests[i] = Dead;
          if (there) requests[i] = Applied;
          if (i == current) remembered = false;
          else closedRemembered = false;
        } else {
          requests -= (i);
        }
      }
    }
  }

  // ---- Small things --------------------------------------------------------------------

  fun holdsItsOwn(what: string) {
    var a: tPos;
    a = conns[via].acked;
    if (a.at == 0) return;
    if (lost(a) && conns[via].held != NotHeld) {
      // "Nobody is told if its node did not count in the replacement."
      if (conns[via].held == HeldAtReturn) reach("R13 a commit that returned with here = true is gone, and its caller is not told");
      else reach("R24 a commit whose position was waited for is gone, and its caller is not told");
      forgetAcked(via);
      return;
    }
    assert reached(a), what;
  }

  fun dropPosition(c: int) {
    conns[c].must = default(tPos);
    conns[c].left = LeftByCommit;
  }

  fun forgetAcked(c: int) {
    conns[c].acked = default(tPos);
    conns[c].ackedInsert = false;
    conns[c].held = NotHeld;
  }

  // commit() has returned. What can still happen to its request stays.
  fun letGo(i: int) {
    if (requests[i] != InFlight && requests[i] != Thrown) requests -= (i);
  }

  fun reached(p: tPos): bool { return applied >= p.at && !lost(p); }

  // Whether the leader's history has another entry, or none, at this position.
  fun lost(p: tPos): bool { return p.epoch < epoch && p.at > common; }

  // wait() answers OtherHistory: this node has the marker of a later history, begun below
  // the position.
  fun otherHistory(p: tPos): bool { return lost(p) && applied > common && !ruleIs(ConnWaitIgnoresMarker); }

  // Whether another node has written the row that UPDATEs and locks are for.
  fun writtenSince(first: int, end: int): bool {
    var i: int;
    i = first;
    while (i < end) {
      if (log[i] == 0) return true;
      i = i + 1;
    }
    return false;
  }

  fun copies(prefix: int): int {
    var i: int;
    var n: int;
    while (i < prefix) {
      if (log[i] > 0 && log[i] < 10) n = n + 1;
      i = i + 1;
    }
    return n;
  }
}

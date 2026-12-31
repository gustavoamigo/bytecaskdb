// SPDX-License-Identifier: MIT
// Hidden row ids of one table without a primary key:
// > [sql] *Hidden row ids that nodes cannot share*
//
// Transactions of several nodes insert, rows are deleted, a node is killed and started
// again, the leader is restarted, and another node replaces it. An id is its range times
// 10 plus its count, from 1. A node copied again is a restart followed by ingest: the copy
// holds a prefix of the leader's log. The snapshot and the INSERT of a transaction are two
// steps, so an autocommit INSERT and one in a transaction that has read before are the
// same here.
//
// S7  an insert into the table is never refused, except past the end of its range:
//     neither as a duplicate by its own node (23505) nor as a conflict by the
//     leader (40001)
// L1  no insert replaces a row

enum tIdRule {
  IdAsWritten,
  // One rule of the design removed or changed.
  IdSnapshotFirst,      // only an INSERT needs the catch_up(); a snapshot may be older than it
  IdSeedLatestOnly,     // the seed is read from the latest state alone
  IdScansOnce,          // only the insert that seeds scans its older snapshot
  IdSeedWholeTable,     // the seed is the greatest id of the table, in whatever range
  IdSeedAtOpen,         // a range is seeded from what the node opened with, with no catch_up()
  IdCatchUpDoesNotWait, // catch_up() returns before the node has reached the position
  IdSharedRange,        // every node draws from one range
  IdReseeds,            // each insert scans again instead of counting
  IdCountsPastRange,    // the count stops at the largest integer, not at the end of its range
  IdOldSessionLives,    // the package: a new session does not end the node's earlier one
  IdNoLeaderCheck       // the plan does not check its key at the leader
}

type tIdTxn = (node: int, base: int);
type tIdNode = (
  up: bool,
  applied: int,     // the entries it holds
  session: int,
  target: int,      // the position its first catch_up() waits for, -1 before it has asked
  caughtUp: bool,   // whether it has succeeded since the database was opened
  next: int,        // the next count to hand out, 0 before the seed
  seededAt: int);   // the state the seed was read from
type tIdEntry = (put: bool, id: int);
type tIdPlan = (node: int, session: int, base: int, id: int);
type tIdConfig = (
  rule: tIdRule,
  deny: string,
  nodes: int,       // the nodes that insert
  before: int,      // the rows the first node wrote before, received by every node
  last: int,        // the last count of a range
  inserts: int,
  deletes: int,
  kills: int,       // of the first node
  leaderRestarts: int,
  replacements: int, // another node leads, with any part of the log
  numbers: tIdNumbers);

// The row id node numbers of the two nodes.
enum tIdNumbers {
  IdNumberEach,        // as written: one number for one node id, for good
  IdNumberShared,      // both have one number, by mistake
  IdNumberMoved,       // the second takes the number of the first once that is stopped
  IdNumberMovedLater   // and once the leader has been restarted since
}

enum tIdStep {
  // The leader
  IdLeaderDecides,
  // A node, and its clients
  IdNodeIngests, IdCatchUpBegins, IdCatchUpSucceeds, IdClientBegins, IdClientInserts, IdClientDeletes,
  // Crashes and the operator
  IdNodeKilled, IdNodeStarts, IdLeaderRestarts, IdOperatorPromotes
}

machine RowIds {
  var cfg: tIdConfig;
  // The steps that may come next. Empty between two steps.
  var next: seq[(tIdStep, int)];
  var log: seq[tIdEntry];
  var nodes: seq[tIdNode];
  // The transactions that have their snapshot and have not inserted.
  var txns: seq[tIdTxn];
  var network: seq[tIdPlan];
  // The leader's open session of each node, 0 for none.
  var open: seq[int];
  var sessions: int;
  var begun: int;
  var deleted: int;
  var kills: int;
  var leaderRestarts: int;
  var replacements: int;

  start state Run {
    entry (c: tIdConfig) {
      cfg = c;
      while (sizeof(log) < cfg.before) log += (sizeof(log), (put = true, id = 11 + sizeof(log)));
      while (sizeof(nodes) < cfg.nodes) {
        nodes += (0, opened(cfg.before));
        open += (0, 0);
      }
      send this, eStep;
    }

    on eStep do {
      var s: (tIdStep, int);
      nodesAndLeaderMay();
      faultsMay();
      if (sizeof(next) == 0) return;
      s = choose(next);
      next = default(seq[(tIdStep, int)]);
      print format("step {0} {1}", s.0, s.1);
      nodesAndLeaderDo(s.0, s.1);
      faultsDo(s.0, s.1);
      send this, eStep;
    }
  }

  fun reach(what: string) {
    assert cfg.deny != what, what;
  }

  // A database just opened: nothing in memory, no catch_up() yet.
  fun opened(applied: int): tIdNode {
    return (up = true, applied = applied, session = 0, target = -1, caughtUp = false, next = 0, seededAt = 0);
  }

  fun may(s: tIdStep, i: int) { next += (sizeof(next), (s, i)); }

  // ---- The nodes, their clients and the leader -------------------------------------------

  fun nodesAndLeaderMay() {
    var i: int;
    var n: tIdNode;
    while (i < cfg.nodes) {
      n = nodes[i];
      if (n.up) {
        if (n.applied < sizeof(log)) may(IdNodeIngests, i);
        if (!n.caughtUp && cfg.rule != IdSeedAtOpen && mayInsert(i)) {
          if (n.target < 0) may(IdCatchUpBegins, i);
          else if (n.applied >= n.target || cfg.rule == IdCatchUpDoesNotWait) may(IdCatchUpSucceeds, i);
        }
        // > [sql] "It comes before the snapshot of every transaction that can write, so none of those is older than it."
        if (begun < cfg.inserts && mayInsert(i) &&
            (n.caughtUp || cfg.rule == IdSnapshotFirst || cfg.rule == IdSeedAtOpen)) {
          may(IdClientBegins, i);
        }
      }
      i = i + 1;
    }
    i = 0;
    while (i < sizeof(txns)) {
      if (nodes[txns[i].node].caughtUp || cfg.rule == IdSeedAtOpen) may(IdClientInserts, i);
      i = i + 1;
    }
    i = 0;
    while (deleted < cfg.deletes && i < sizeof(log)) {
      if (log[i].put && holds(log[i].id, sizeof(log))) may(IdClientDeletes, log[i].id);
      i = i + 1;
    }
    i = 0;
    while (i < sizeof(network)) {
      may(IdLeaderDecides, i);
      i = i + 1;
    }
  }

  fun nodesAndLeaderDo(s: tIdStep, i: int) {
    if (s == IdLeaderDecides) {
      arrive(network[i]);
      network -= (i);
    } else if (s == IdNodeIngests) {
      nodes[i].applied = nodes[i].applied + 1;
    } else if (s == IdCatchUpBegins) {
      openSession(i);
      nodes[i].target = sizeof(log);
    } else if (s == IdCatchUpSucceeds) {
      nodes[i].caughtUp = true;
      nodes[i].target = -1;
    } else if (s == IdClientBegins) {
      begun = begun + 1;
      txns += (sizeof(txns), (node = i, base = nodes[i].applied));
    } else if (s == IdClientInserts) {
      insertRow(txns[i]);
      txns -= (i);
    } else if (s == IdClientDeletes) {
      // On any connection of any node.
      deleted = deleted + 1;
      log += (sizeof(log), (put = false, id = i));
    }
  }

  // ---- Crashes and the operator --------------------------------------------------------

  fun faultsMay() {
    var i: int;
    if (nodes[0].up && kills < cfg.kills && sessions > 0) may(IdNodeKilled, 0);
    while (i < cfg.nodes) {
      if (!nodes[i].up && !moved()) may(IdNodeStarts, i);
      i = i + 1;
    }
    if (leaderRestarts < cfg.leaderRestarts && sessions > 0 && !(moved() && nodes[0].up)) {
      may(IdLeaderRestarts, 0);
    }
    i = cfg.before;
    while (replacements < cfg.replacements && sessions > 0 && i <= sizeof(log)) {
      may(IdOperatorPromotes, i);
      i = i + 1;
    }
  }

  fun faultsDo(s: tIdStep, i: int) {
    if (s == IdNodeKilled) {
      // Memory is lost: the counter, the session, the snapshots. What was sent is not.
      kills = kills + 1;
      nodes[i] = opened(nodes[i].applied);
      nodes[i].up = false;
      endTxns(i);
    } else if (s == IdNodeStarts) {
      nodes[i].up = true;
    } else if (s == IdLeaderRestarts) {
      leaderRestarts = leaderRestarts + 1;
      while (sizeof(open) > 0) open -= (0);
      while (sizeof(open) < cfg.nodes) open += (0, 0);
    } else if (s == IdOperatorPromotes) {
      replaceLeader(i);
    }
  }

  // Another node leads from the first `kept` entries. Every node is restarted, and one
  // that held more is copied again. What was sent to the old leader is never applied.
  fun replaceLeader(kept: int) {
    var n: int;
    replacements = replacements + 1;
    if (kept < sizeof(log)) reach("R6 a replacement of the leader loses rows");
    while (sizeof(log) > kept) log -= (sizeof(log) - 1);
    log += (sizeof(log), (put = false, id = 0));
    while (sizeof(network) > 0) network -= (0);
    while (n < cfg.nodes) {
      if (nodes[n].applied > kept) {
        reach("R7 a node that inserts is copied again after a replacement");
        nodes[n].applied = kept;
      }
      nodes[n] = opened(nodes[n].applied);
      open[n] = 0;
      endTxns(n);
      n = n + 1;
    }
  }

  // ---- What the design says ------------------------------------------------------------

  // > [sql] "The seed is the same one-step reverse scan, over the node's own range. An insert
  // > whose snapshot is older than the seed scans that snapshot too, and moves the
  // > counter past what it finds."
  // Executed under one lock.
  fun insertRow(t: tIdTxn) {
    var n: tIdNode;
    var id: int;
    var seeds: bool;
    n = nodes[t.node];
    seeds = n.next == 0;
    if (seeds || cfg.rule == IdReseeds) {
      n.next = greatest(range(t.node), n.applied) + 1;
      n.seededAt = n.applied;
      if (n.next > 1) reach("R1 a range was seeded above the rows of an earlier process");
    }
    if (t.base < n.seededAt && cfg.rule != IdSeedLatestOnly && (seeds || cfg.rule != IdScansOnce) &&
        greatest(range(t.node), t.base) >= n.next) {
      reach("R4 a snapshot held a greater id than the counter");
      n.next = greatest(range(t.node), t.base) + 1;
    }
    // > [sql] "The count stops at the end of the range, not at the largest 64-bit integer: past it is the next node's range. An insert there is refused."
    if (n.next > cfg.last && cfg.rule != IdCountsPastRange) {
      reach("R5 an insert was refused at the end of its range");
      nodes[t.node] = n;
      return;
    }
    id = range(t.node) * 10 + n.next;
    // The integer after the last of a range is the first of the next one.
    if (n.next > cfg.last) id = (range(t.node) + 1) * 10 + n.next - cfg.last;
    // The other node's range is the higher one.
    if (cfg.rule == IdSeedWholeTable && greatest(2, n.applied) > 0) id = 20 + greatest(2, n.applied) + 1;
    n.next = n.next + 1;
    nodes[t.node] = n;
    assert !holds(id, t.base), "S7 23505 on a table without a key";
    openSession(t.node);
    network += (sizeof(network), (node = t.node, session = nodes[t.node].session, base = t.base, id = id));
  }

  // > [cluster] "Opening a session ends the same node's earlier sessions immediately and is
  // > answered only once their running requests have ended."
  // The threads of a process share one, and replace it once the leader refuses it.
  fun openSession(node: int) {
    if (nodes[node].session != 0 && open[node] == nodes[node].session) return;
    sessions = sessions + 1;
    nodes[node].session = sessions;
    open[node] = sessions;
  }

  fun arrive(p: tIdPlan) {
    var i: int;
    if (open[p.node] != p.session) {
      reach("R2 a plan of an ended session arrived");
      if (cfg.rule != IdOldSessionLives) return;
    }
    if (p.session != nodes[p.node].session) reach("R3 a plan of an earlier process was applied");
    if (cfg.rule != IdNoLeaderCheck) {
      // The plan is checked by its read point: a key written since, or written
      // and deleted, is a conflict.
      i = p.base;
      while (i < sizeof(log)) {
        assert log[i].id != p.id, "S7 40001 on a table without a key";
        i = i + 1;
      }
    }
    assert !holds(p.id, sizeof(log)), "L1 an insert replaced a row";
    log += (sizeof(log), (put = true, id = p.id));
  }

  // ---- Small things --------------------------------------------------------------------

  fun endTxns(node: int) {
    var i: int;
    i = sizeof(txns) - 1;
    while (i >= 0) {
      if (txns[i].node == node) txns -= (i);
      i = i - 1;
    }
  }

  fun moved(): bool { return cfg.numbers == IdNumberMoved || cfg.numbers == IdNumberMovedLater; }

  fun mayInsert(node: int): bool {
    if (!moved() || node == 0) return true;
    return !nodes[0].up && (cfg.numbers == IdNumberMoved || leaderRestarts > 0);
  }

  fun range(node: int): int {
    if (cfg.numbers != IdNumberEach || cfg.rule == IdSharedRange) return 1;
    return node + 1;
  }

  fun holds(id: int, prefix: int): bool {
    var i: int;
    var held: bool;
    while (i < prefix) {
      if (log[i].id == id) held = log[i].put;
      i = i + 1;
    }
    return held;
  }

  fun greatest(r: int, prefix: int): int {
    var i: int;
    var max: int;
    while (i < prefix) {
      if (log[i].id / 10 == r && log[i].id - r * 10 > max && holds(log[i].id, prefix)) max = log[i].id - r * 10;
      i = i + 1;
    }
    return max;
  }
}

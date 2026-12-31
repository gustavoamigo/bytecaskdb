// SPDX-License-Identifier: MIT
// The published catalog of one node:
// > [sql] *Seeing another node's schema changes*
//
// Statements and DDLs of one follower run side by side while it ingests DDLs of
// its own and of another node. Each step is one read or write of what the threads
// share: the published catalog, the engine's state, the log. A catalog is a
// version and an object: two loads of one version are two objects.
//
// S3  a statement never runs with a catalog version different from its snapshot's, nor a
//     plan bound at another one
// S4  it is bound against a catalog at least as new as the engine held when it began
// S5  the published catalog never goes back and is never ahead of the engine
// S6  no statement waits for another's work: when every other thread, the leader and
//     the ingest stop at any point, a statement that has begun ends by itself
// S8  a DDL is refused only if another DDL was committed, or is in progress

enum tCatRule {
  CatAsWritten,
  // What the SQL layer does without a cluster.
  CatPinWaits,             // pin() waits while a DDL of this node is being committed
  CatBindPublished,        // a statement is bound against the published catalog, unchecked
  CatCompareObjects,       // a DDL whose base is not the published object is refused
  // One rule of the design removed or changed.
  CatPublishNotHere,       // a commit publishes its own before the node has reached it
  CatPublishUnknown,       // a commit publishes its own after an Unknown
  CatPinStoresAny,         // pin() stores what it loaded, newer or not
  CatCommitStoresAny,      // a commit stores its own, newer or not
  CatCheckThenStore,       // "newer" is checked, and the store is a step of its own
  CatPinKeepsPublished,    // pin() uses the published catalog once it has lost the swap
  CatPinTrustsPublished,   // pin() does not compare the versions of the catalog and the snapshot
  CatRunsOldPlan,          // a plan bound before a DDL arrived runs on the newer snapshot
  // Simpler designs.
  CatCommitNeverPublishes, // only pin() publishes
  CatNoBaseCheck           // a DDL's base is checked by the plan's guard alone
}

// An object is named by the thread that loaded or built it, 0 for the one at open.
type tCatalog = (ver: int, obj: int);
enum tCatPc {
  CatIdle, CatLoad, CatSnap, CatPublish, CatStore, CatBaseCheck, CatSent, CatPublishOwn, CatStoreOwn, CatDone
}
type tCatActor = (
  ddl: bool,
  pc: tCatPc,
  binding: bool,     // this pin is the one it is bound at; the next one, the one it runs at
  began: int,        // the version the engine held when it began
  cat: tCatalog,
  snap: int,         // its snapshot's version
  bound: int,        // the version it is bound at
  own: tCatalog,     // what a DDL publishes
  request: tRequest);

type tCatConfig = (
  rule: tCatRule, deny: string, statements: int, ddls: int, others: int,
  alone: bool);      // S6: at any point everything but one statement may stop for good

enum tCatStep {
  // The leader, and a DDL of another node
  CatLeaderDecides, CatOtherNodeRunsDdl,
  // This node: its loop, and the reply to a DDL of its own
  CatNodeIngests, CatRepliesHere, CatRepliesNotHere, CatRepliesUnknown, CatRepliesConflict,
  // The next step of a statement or a DDL of this node
  CatThreadGoesOn,
  // Everything but one statement stops for good
  CatOthersStop
}

machine Catalog {
  var cfg: tCatConfig;
  // The steps that may come next. Empty between two steps.
  var next: seq[(tCatStep, int)];

  // The catalog version after each DDL in the leader's log.
  var log: seq[int];
  var others: int;
  // The index in `log` this node has ingested.
  var engine: int;

  var published: tCatalog;
  // The highest version published so far.
  var highest: int;

  // The lock a DDL holds from its prepare to its publication; only try-locked.
  var ddlRunning: bool;
  var actors: seq[tCatActor];

  // The one statement that still runs, -1 while everything does, and its steps since.
  var alone: int;
  var aloneSteps: int;

  start state Run {
    entry (c: tCatConfig) {
      var a: tCatActor;
      cfg = c;
      alone = -1;
      log += (0, 1);
      published = (ver = 1, obj = 0);
      highest = 1;
      while (sizeof(actors) < cfg.statements + cfg.ddls) {
        a.ddl = sizeof(actors) < cfg.ddls;
        actors += (sizeof(actors), a);
      }
      send this, eStep;
    }

    on eStep do {
      var s: (tCatStep, int);
      if (alone < 0) systemMay();
      threadsMay();
      if (sizeof(next) == 0) {
        assert alone < 0 || actors[alone].pc == CatDone, "S6 a statement waits for another's DDL";
        return;
      }
      s = choose(next);
      next = default(seq[(tCatStep, int)]);
      print format("step {0} {1}", s.0, s.1);
      take(s.0, s.1);
      assert published.ver <= log[engine], "S5 the published catalog is ahead of the engine";
      assert published.ver >= highest, "S5 the published catalog went back";
      highest = published.ver;
      send this, eStep;
    }
  }

  fun reach(what: string) {
    assert cfg.deny != what, what;
  }

  fun may(s: tCatStep, i: int) { next += (sizeof(next), (s, i)); }

  // The leader, the node's loop and the replies.
  fun systemMay() {
    var i: int;
    if (others < cfg.others) may(CatOtherNodeRunsDdl, 0);
    if (engine < sizeof(log) - 1) may(CatNodeIngests, 0);
    while (i < sizeof(actors)) {
      if (actors[i].ddl && actors[i].request == InFlight && actors[i].own.ver > 0) may(CatLeaderDecides, i);
      if (actors[i].pc == CatSent) {
        may(CatRepliesUnknown, i);
        if (actors[i].request == Refused) may(CatRepliesConflict, i);
        if (actors[i].request == Applied && log[engine] >= actors[i].own.ver) may(CatRepliesHere, i);
        if (actors[i].request == Applied && log[engine] < actors[i].own.ver) may(CatRepliesNotHere, i);
      }
      i = i + 1;
    }
  }

  // The statements and DDLs of this node.
  fun threadsMay() {
    var i: int;
    while (i < sizeof(actors)) {
      if ((alone < 0 || alone == i) && actors[i].pc != CatSent && actors[i].pc != CatDone && !waits(i)) {
        may(CatThreadGoesOn, i);
      }
      if (alone < 0 && cfg.alone && !actors[i].ddl && actors[i].pc != CatIdle && actors[i].pc != CatDone) {
        may(CatOthersStop, i);
      }
      i = i + 1;
    }
  }

  // The wait of the layer as it is: the engine is ahead of the catalog and a DDL of
  // this node is between its commit and its publication.
  fun waits(i: int): bool {
    return cfg.rule == CatPinWaits && !actors[i].ddl && actors[i].pc == CatSnap &&
        ddlRunning && actors[i].cat.ver != log[engine];
  }

  fun take(s: tCatStep, i: int) {
    if (alone >= 0) {
      aloneSteps = aloneSteps + 1;
      assert aloneSteps <= 8, "S6 a statement does not end by itself";
    }
    if (s == CatNodeIngests) {
      engine = engine + 1;
    } else if (s == CatOtherNodeRunsDdl) {
      others = others + 1;
      log += (sizeof(log), latest() + 1);
    } else if (s == CatLeaderDecides) {
      // > [sql] "It guards the catalog's version, so of two on any nodes one conflicts, and object ids cannot be given out twice."
      if (latest() == actors[i].cat.ver) {
        actors[i].request = Applied;
        log += (sizeof(log), actors[i].own.ver);
      } else {
        actors[i].request = Refused;
      }
    } else if (s == CatThreadGoesOn) {
      act(i);
    } else if (s == CatRepliesHere) {
      ended(i, cfg.rule != CatCommitNeverPublishes);
    } else if (s == CatRepliesNotHere) {
      reach("R3 a DDL returned before its node had reached it");
      ended(i, cfg.rule == CatPublishNotHere);
    } else if (s == CatRepliesUnknown) {
      if (actors[i].request == Applied) reach("R4 the outcome of a committed DDL was Unknown");
      ended(i, cfg.rule == CatPublishUnknown);
    } else if (s == CatRepliesConflict) {
      ended(i, false);
    } else if (s == CatOthersStop) {
      alone = i;
    }
  }

  fun ended(i: int, publish: bool) {
    // > [sql] "A DDL commit publishes its own only when node.snapshot() shows it (here = true)."
    if (publish) {
      actors[i].pc = CatPublishOwn;
    } else {
      actors[i].pc = CatDone;
      ddlRunning = false;
    }
  }

  // One step of a statement or a DDL: it loads the published catalog, takes its snapshot,
  // publishes what it had to load, and the same again to run. A DDL then checks its base,
  // commits and publishes.
  fun act(i: int) {
    var a: tCatActor;
    a = actors[i];
    if (a.pc == CatIdle) {
      actors[i].began = log[engine];
      actors[i].binding = true;
      actors[i].pc = CatLoad;
    } else if (a.pc == CatLoad) {
      actors[i].cat = published;
      actors[i].pc = CatSnap;
      if (a.binding && cfg.rule == CatBindPublished) bind(i);
    } else if (a.pc == CatSnap) {
      snapshot(i);
    } else if (a.pc == CatPublish) {
      // > [sql] "It is only ever replaced by a newer version, by pin() and by a DDL commit, comparing and replacing in one atomic step."
      if (a.cat.ver > published.ver || cfg.rule == CatPinStoresAny) {
        if (cfg.rule == CatCheckThenStore) {
          actors[i].pc = CatStore;
          return;
        }
        published = a.cat;
      } else {
        reach("R2 a pin lost the publication and kept an object of its own");
        if (cfg.rule == CatPinKeepsPublished) actors[i].cat = published;
      }
      pinned(i);
    } else if (a.pc == CatStore) {
      published = a.cat;
      pinned(i);
    } else if (a.pc == CatBaseCheck) {
      checkBase(i);
    } else if (a.pc == CatPublishOwn) {
      if (a.own.ver > published.ver || cfg.rule == CatCommitStoresAny) {
        if (cfg.rule == CatCheckThenStore) {
          actors[i].pc = CatStoreOwn;
          return;
        }
        published = a.own;
      } else {
        reach("R5 a pin published a DDL's version before its commit did");
      }
      ended(i, false);
    } else if (a.pc == CatStoreOwn) {
      published = a.own;
      ended(i, false);
    }
  }

  // > [sql] "When the versions differ it loads the catalog from its own snapshot, as it does already for a change it did not make."
  fun snapshot(i: int) {
    actors[i].snap = log[engine];
    if (actors[i].cat.ver == log[engine] || (cfg.rule == CatPinTrustsPublished && !actors[i].binding)) {
      pinned(i);
      return;
    }
    if (ddlRunning && !actors[i].ddl) {
      reach("R1 a statement met a newer engine state while a DDL of its node had no reply");
    }
    actors[i].cat = (ver = log[engine], obj = i + 1);
    actors[i].pc = CatPublish;
  }

  fun pinned(i: int) {
    if (actors[i].binding) {
      bind(i);
      // A DDL is bound at the catalog it pinned, and builds on it.
      if (actors[i].ddl) actors[i].pc = CatBaseCheck;
      return;
    }
    assert actors[i].cat.ver == actors[i].snap, "S3 a catalog that is not its snapshot's";
    if (actors[i].bound != actors[i].cat.ver && cfg.rule != CatRunsOldPlan) {
      // The plan was bound before a DDL that has arrived since: bound again.
      reach("R6 a DDL arrived between a statement's binding and its snapshot");
      actors[i].binding = true;
      actors[i].pc = CatLoad;
      return;
    }
    assert actors[i].bound == actors[i].snap, "S3 a plan bound at another version than its snapshot's";
    // It runs. Nothing of it is read again.
    actors[i] = default(tCatActor);
    actors[i].pc = CatDone;
  }

  // > [sql] "a statement is bound against a catalog at least as new as the committed snapshot holds when it starts."
  fun bind(i: int) {
    assert actors[i].cat.ver >= actors[i].began, "S4 bound against a catalog older than the engine";
    actors[i].bound = actors[i].cat.ver;
    actors[i].binding = false;
    actors[i].pc = CatLoad;
  }

  // commit_locked: a DDL whose base is no longer the published catalog is
  // refused at once, 40001.
  fun checkBase(i: int) {
    var a: tCatActor;
    var stale: bool;
    a = actors[i];
    if (ddlRunning) {
      reach("R7 a DDL was refused because another of its node was in progress");
      actors[i].pc = CatDone;
      return;
    }
    stale = a.cat.ver != published.ver;
    if (cfg.rule == CatCompareObjects) stale = a.cat.obj != published.obj;
    if (cfg.rule == CatNoBaseCheck) stale = false;
    if (stale) {
      assert latest() > a.cat.ver, "S8 a DDL refused with no other DDL";
      actors[i].pc = CatDone;
      return;
    }
    ddlRunning = true;
    // A transaction's version is its base plus one for each DDL in it.
    actors[i].own = (ver = a.cat.ver + 2, obj = i + 1);
    actors[i].request = InFlight;
    actors[i].pc = CatSent;
  }

  fun latest(): int { return log[sizeof(log) - 1]; }
}

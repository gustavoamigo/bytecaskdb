// SPDX-License-Identifier: MIT
// One node's directories while a copy is fetched, swapped in or given up, with a
// crash between any two steps:
// > [cluster] *A node on an abandoned history*
// World.p takes these as single steps.
//
// Name 0 is the live database (<dir>). Name 1 is <dir>.copy-staging (while fetched,
// or a copy given up before the swap). Name 2 is <dir>.copy-ready (complete and
// synced, ready to swap). Name 3 is <dir>.copy-old (the old <dir> moved aside during
// step 1 of a two-step POSIX swap, then deleted). On POSIX, rename() fails with
// ENOTEMPTY if the target directory already exists and is non-empty, so any leftover
// name 3 must be removed and synced before step 1 of the next swap. The process sees
// every rename at once. After a power cut the parent directory is what it was after
// one of the renames since the last sync, whichever. A process that is killed loses
// none of them. Removing a directory is two steps: some of its files are gone, then
// all of it. While the node is down the operator may empty its directory, in one step;
// it then has no data until a copy is swapped in.

event eDirStep;

enum tDirRule {
  DirText,             // the text: each rename is synced in the parent before the next step
  SyncedAtRemoval,     // a rename is synced only before something is removed
  GivenUpSynced,       // ... or when it is the rename of a copy that is given up
  SwapSynced,          // ... or when it is one of the renames of a swap
  GivenUpLate,         // a copy is given up only after the write
  GivenUpInPlace,      // it is removed under the second name
  ReplacedSecond,      // the swap exchanges the names: the old directory gets the second
  FetchedSecond,       // a copy is fetched under the second name
  RenamedUnsynced,     // it gets the second name before its files are synced
  RemovedUnsynced,     // it is renamed, and removed before that is synced
  OpenRemovesUnsynced, // the next open removes it before that rename is synced
  RestartGivesUp,      // a restart gives a complete copy up too
  EmptiedAlone,        // the operator removes the directory, and leaves what is beside it
  WithoutStoreIgnores, // an open without the store knows none of the copy names
  WithoutStoreSwaps,   // it swaps .copy-ready in, and leaves .copy-staging alone
  OldNotCleared,       // step 1 of a swap renames <dir> to .copy-old without removing a leftover .copy-old
  DirReached           // denies that a node opens a copy in the place of its log
}

// What the node is doing: its database is open; the same, and it has just given a
// copy up; between the two renames of a swap; not running, or not open yet.
enum tDirAt { Opened, GivenUp, Moved, Down }

enum tDirStep {
  // The node runs.
  DWrite, DFetch, DFetched, DComplete, DMoveOld, DMoveCopy, DGiveUp, DSync, DRemove,
  // It stops, and is opened again, with the store or without it.
  DKill, DPowerCut, DEmptied, DOpen, DOpenWithoutStore
}

type tDirCfg = (rule: tDirRule, writes: int, copies: int, crashes: int, empties: int);

machine Dirs {
  var c: tDirCfg;
  var par: map[int, int];         // the parent: name -> directory
  var was: seq[map[int, int]];    // the same after each rename since the last sync, the synced one first
  var whole: map[int, bool];      // directory -> none of its files is missing
  var synced: map[int, bool];     // its files are on the disk
  var holds: map[int, int];       // how new its log is: every write and every copy is newer than all before
  var at: tDirAt;
  var due: bool;                  // the last rename of this process is not synced
  var fetching: bool;             // name 1 is a copy on its way, not a directory to remove
  var clock: int;
  var told: int;                  // what the node has reported or led with
  var noData: bool;               // the operator emptied it, and it has reported nothing since
  var writes: int; var copies: int; var crashes: int; var empties: int;

  start state Running {
    entry (cfg: tDirCfg) {
      c = cfg;
      par[0] = 0; whole[0] = true; synced[0] = true; holds[0] = 0;
      send this, eDirStep;
    }
    on eDirStep do {
      var s: seq[tDirStep];
      s = Steps();
      if (sizeof(s) == 0) { return; }
      Take(choose(s));
      send this, eDirStep;
    }
  }

  fun Steps(): seq[tDirStep] {
    var s: seq[tDirStep];
    if (crashes < c.crashes) { s += (0, DPowerCut); if (at != Down) { s += (0, DKill); } }
    if (at == Down && empties < c.empties) { s += (0, DEmptied); }
    if (at == Down) { s += (0, DOpen); s += (0, DOpenWithoutStore); return s; }
    if (due && SyncsNow()) {
      s += (0, DSync);
      if (c.rule == RemovedUnsynced && at == GivenUp && 1 in par) { s += (0, DRemove); }
      return s;
    }
    if (at == Moved) { s += (0, DMoveCopy); return s; }
    if (writes < c.writes && !noData && (!(2 in par) || c.rule == GivenUpLate || Garbage())) { s += (0, DWrite); }
    if (at != Opened) { return s; }
    if (copies < c.copies && !(1 in par) && !(2 in par)) { s += (0, DFetch); }
    if (fetching) {
      if (whole[Copy()]) { s += (0, DComplete); } else { s += (0, DFetched); }
    } else if (1 in par) {
      s += (0, DRemove);
    } else if (3 in par) {
      s += (0, DRemove);
    }
    if (2 in par && !fetching) {
      if (Garbage()) { s += (0, DRemove); }
      else if (noData) { s += (0, DMoveCopy); }
      else {
        if (!(3 in par) || c.rule == OldNotCleared) { s += (0, DMoveOld); }
        if (writes < c.writes) { s += (0, DGiveUp); }
      }
    }
    return s;
  }

  // > [cluster] "rename <dir>.copy-staging to <dir>.copy-ready and fsync the parent directory."
  // > [cluster] "rename .copy-ready back to .copy-staging and fsync the parent before leading, ingesting, or resuming."
  fun SyncsNow(): bool {
    if (c.rule == SyncedAtRemoval) { return false; }
    if (c.rule == GivenUpSynced) { return at == GivenUp; }
    if (c.rule == SwapSynced) { return at != GivenUp; }
    return true;
  }

  fun Copy(): int { if (c.rule == FetchedSecond) { return par[2]; } return par[1]; }

  // A directory under the second name that is not to be swapped in:
  // > [cluster] "Only a complete copy that may still be swapped in ever has the .copy-ready name."
  fun Garbage(): bool {
    return 2 in par && !fetching && ((0 in par && holds[par[2]] < holds[par[0]]) || !whole[par[2]]);
  }

  // A rename in the parent, or a directory gone from it (b is -1).
  // POSIX rename() cannot overwrite a non-empty directory (ENOTEMPTY).
  fun Rename(a: int, b: int) {
    assert b < 0 || !(b in par), format("D1 rename onto existing directory {0} fails with ENOTEMPTY", b);
    was += (sizeof(was), par);
    if (b >= 0) { par[b] = par[a]; due = true; }
    par -= (a);
  }

  fun Sync() { was = default(seq[map[int, int]]); due = false; }

  fun Take(k: tDirStep) {
    print format("STEP {0} | names {1}, whole {2}, newest {3}, unsynced {4}", k, par, whole, holds, sizeof(was));
    if (k == DWrite) { Write(); }
    else if (k == DFetch) { Fetch(); }
    else if (k == DFetched) { whole[Copy()] = true; synced[Copy()] = c.rule != RenamedUnsynced; }
    else if (k == DComplete) { fetching = false; if (1 in par) { Rename(1, 2); } }
    else if (k == DMoveOld) { MoveOld(); }
    else if (k == DMoveCopy) { Rename(2, 0); OpenDatabase(); }
    else if (k == DGiveUp) { GiveUp(); }
    else if (k == DSync) { Sync(); if (at == Opened && 0 in par) { Reports(); } }
    else if (k == DRemove) {
      if (Garbage()) { Remove(2); }
      else if (1 in par && !fetching) { Remove(1); }
      else { Remove(3); }
    }
    else if (k == DKill) { crashes = crashes + 1; at = Down; fetching = false; due = false; }
    else if (k == DPowerCut) { PowerCut(); }
    else if (k == DEmptied) { Emptied(); }
    else { OpenNode(k == DOpenWithoutStore); }
  }

  // The node ingests a slice, or leads and appends its marker. Then it reports.
  fun Write() {
    writes = writes + 1; clock = clock + 1;
    holds[par[0]] = clock;
    told = clock;
    fetching = false;
    at = Opened;
  }

  fun Reports() { told = holds[par[0]]; noData = false; }

  // > [cluster] "The follower streams each file with COPY_CHUNK(copy_session_id, file_id, offset, max_bytes) (renewing the lease on each chunk) into <dir>.copy-staging, syncs each file, fsyncs the staging directory, and sends COPY_END(copy_session_id)."
  fun Fetch() {
    var d: int;
    copies = copies + 1; clock = clock + 1;
    d = copies;
    was += (sizeof(was), par);
    if (c.rule == FetchedSecond) { par[2] = d; } else { par[1] = d; }
    whole[d] = false; synced[d] = false; holds[d] = clock;
    fetching = true;
  }

  // Step 1 of the two-step POSIX swap: move <dir> (0) to <dir>.copy-old (3).
  fun MoveOld() {
    var d: int;
    if (c.rule == ReplacedSecond) {
      was += (sizeof(was), par);
      d = par[0]; par[0] = par[2]; par[2] = d; due = true;
      OpenDatabase();
      return;
    }
    Rename(0, 3);
    at = Moved;
  }

  // > [cluster] "If a copy is given up before the swap begins, rename .copy-ready back to .copy-staging and fsync the parent before leading, ingesting, or resuming."
  fun GiveUp() {
    if (c.rule == GivenUpInPlace) { whole[par[2]] = false; at = GivenUp; return; }
    Rename(2, 1);
    at = GivenUp;
  }

  // > [cluster] "Remove any pre-existing <dir>.copy-old (e.g. from a prior failed cleanup without a restart) and fsync the parent directory."
  fun Remove(n: int) {
    if (!(due && c.rule == RemovedUnsynced) && !(at == Down && c.rule == OpenRemovesUnsynced)) { Sync(); }
    if (whole[par[n]]) { whole[par[n]] = false; } else { Rename(n, -1); }
  }

  fun PowerCut() {
    var i: int; var d: int;
    crashes = crashes + 1;
    i = choose(sizeof(was) + 1);
    if (i < sizeof(was)) { par = was[i]; }
    Sync();
    foreach (d in keys(whole)) { if (!synced[d]) { whole[d] = false; synced[d] = true; } }
    at = Down; fetching = false;
  }

  // > [cluster] "Empty the directory of any other node that was not a member (vacuum may not have waited for it)"
  // By now the leader is ahead of every directory there was here.
  fun Emptied() {
    empties = empties + 1; clock = clock + 1;
    if (c.rule == EmptiedAlone) { par -= (0); } else { par = default(map[int, int]); }
    Sync();
    noData = true;
    told = clock;
  }

  // > [cluster] "On startup (Node::open), before opening <dir>: if <dir>.copy-ready exists,
  // > remove any leftover <dir>.copy-old (syncing parent) if <dir> still exists, then
  // > finish the swap (rename <dir> to <dir>.copy-old and fsync parent if <dir> exists;
  // > rename <dir>.copy-ready to <dir> and fsync parent). Then delete any .copy-staging
  // > or .copy-old directory and fsync the parent."
  // One step at a time.
  fun OpenNode(withoutStore: bool) {
    if (withoutStore && c.rule == WithoutStoreIgnores) { OpenDatabase(); return; }
    if (1 in par && !(withoutStore && c.rule == WithoutStoreSwaps && 0 in par && !(2 in par))) {
      Remove(1);
      return;
    }
    if (2 in par) {
      if (c.rule == RestartGivesUp) { Remove(2); return; }
      if (0 in par && 3 in par) { Remove(3); return; }
      if (0 in par) { Rename(0, 3); at = Moved; } else { Rename(2, 0); OpenDatabase(); }
      return;
    }
    if (3 in par && !(withoutStore && c.rule == WithoutStoreSwaps && 0 in par)) {
      Remove(3);
      return;
    }
    OpenDatabase();
  }

  fun OpenDatabase() {
    at = Opened;
    if (noData && !(0 in par)) { return; }
    assert 0 in par, "D1 there is no database to open";
    assert whole[par[0]], "D1 the node opens a directory with files missing";
    assert holds[par[0]] >= told,
      format("D1 the node opens a log of {0}, and has reported {1}", holds[par[0]], told);
    assert c.rule != DirReached || par[0] == 0, "a copy opened happened";
    // A node reports the swapped-in database only once the rename is synced in the parent.
    if (!due) { Reports(); }
  }
}

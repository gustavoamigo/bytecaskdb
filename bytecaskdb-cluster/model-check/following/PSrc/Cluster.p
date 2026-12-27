// SPDX-License-Identifier: MIT
// The nodes, the operator and the network as one state, and one atomic step at a
// time. `Offer` says what can happen next, and the checker tries every one.
//
// The machine is grouped by who takes a step: the leader, the nodes that follow,
// the operator, and what goes wrong. A quoted sentence is one of
// bytecaskdb-cluster/docs/cluster_design.md, and is what the code below it models.

event eStep;

// One changes_since slice. `h` is the leader's history up to `last`, a ghost.
type tSlice = (after: int, last: int, marker: int, gone: set[int], retain: int, h: seq[int]);

type tCopy = (n: int, phase: int, h: seq[int], gone: set[int], gone1: set[int], gone2: set[int]);

// Where the operator is in "Replacing the leader by hand". STEP_4: a node is
// chosen. LIST_IN_HAND: Node::promote has returned, and its list is not saved.
enum tAt { NOT_REPLACING, STEP_3, STEP_4, LIST_IN_HAND }

// Whether a node has closed its `DB`, and what the leader had answered it.
enum tClosed { NOT_CLOSED, FORKED, NOT_A_MEMBER, BELOW_ITS_REPORT }

machine Cluster {
  var c: tCfg;             // the test case; its budgets count down

  var ids: seq[int];
  var kinds: seq[tKind];   // by unit id; id 0 is no unit
  var can: seq[tStep];     // what `Offer` has collected

  // Per node, its directory
  var dir: seq[bool];
  var h: seq[seq[int]];
  var gone: seq[set[int]];
  var kv: seq[tKv];
  // its configuration. `leader` -1: a node that does not lead, any will do.
  var leader: seq[int];
  var members: seq[set[int]];
  // and its process.
  // `wrote`: it has its marker of this process. `horizon`: the highest sequence
  // its open found. `rep`: the positions reported to it. `slice`: on its way to it.
  var up: seq[bool];
  var closed: seq[tClosed];
  var wrote: seq[bool];
  var horizon: seq[int];
  var retain: seq[int];
  var rep: seq[map[int, int]];
  var compared: seq[bool];
  var busy: seq[bool];
  var slice: seq[tSlice];

  // What the operator knows
  var cur: int;            // the leader he has named
  var marks: seq[tMark];   // the list of markers
  var list: int;           // which list of members is the newest given out
  var empty: set[int];     // "starts from an empty directory", until step 5 has done it
  // and, while he replaces the leader
  var at: tAt;
  var next: int;           // the chosen node
  var fresh: bool;         // its list is saved, and it has not been started yet
  var hand: seq[tMark];    // what Node::promote returned
  var before: seq[tMark];  // OLD_LIST_BACK: the list that the last one replaced
  var notes: map[int, int];  // the notes of step 4: a node, and its position() before its first promotion
  var failed: set[int];    // could not be promoted, or not be started as leader, and is not repaired
  var leftOut: set[int];   // REPAIRED_LEFT_OUT: could not once

  // Ghosts
  var line: seq[int];      // the last listed leader's history when it was replaced
  var lost: seq[int];      // what the leader, or the promoted node, held when its disk was lost
  var absent: set[int];    // writes that a catch_up() may have shown to be absent
  var read: set[int];      // the nodes up in step 3
  var counted: set[int];   // and those of them that count
  var nobody: bool;        // none of them was right to count, so an abandoned history will lead
  var revived: set[int];   // nodes promoted in that case since the last list was saved
  var parted: map[int, int];  // where a promotion's marker, whose list is not saved, parted a node's history
  var tookOverAt: int;     // how much of its history the leader had when it was chosen
  var replaced: int;
  var handing: int;        // the old leader was healthy, and node handing - 1 had reached it
  var out: set[int];       // nodes a leader's list has lacked since their directory was made
  var initialize: bool;    // INITIALIZE_OPTION: it is still set
  var unlisted: bool;      // SERVES_EARLY: the leader's list is not saved

  var copy: tCopy;
  var kept: bool;          // COPY_KEEPS_FILES: a first file is left from an earlier try
  var copying: bool;       // the leader holds back its vacuum for a copy

  start state Run {
    entry (cfg: tCfg) {
      c = cfg;
      initialize = INITIALIZE_OPTION in c.rules;
      Begin();
      send this, eStep;
    }

    on eStep do {
      var steps: seq[tStep];
      var s: tStep;
      Offer();
      steps = can;
      can = default(seq[tStep]);
      if (sizeof(c.steps) > 0) {
        s = c.steps[0];
        c.steps -= (0);
        assert Has(steps, s), format("SCRIPT {0} is not enabled", s);
        Do(s);
      } else {
        if (!c.freely) { return; }
        if (sizeof(steps) == 0) { AtRest(); return; }
        Do(choose(steps));
      }
      send this, eStep;
    }
  }

  fun Begin() {
    var n: int;
    var all: seq[int];
    kinds += (0, MARK);
    while (sizeof(ids) < sizeof(c.at)) { ids += (sizeof(ids), sizeof(ids)); }
    while (n < sizeof(c.units)) {
      kinds += (n + 1, c.units[n]);
      all += (n, n + 1);
      n = n + 1;
    }
    foreach (n in ids) {
      dir += (n, c.at[n] >= 0);
      if (c.at[n] >= 0) { h += (n, Cut(all, c.at[n])); } else { h += (n, default(seq[int])); }
      gone += (n, default(set[int]));
      kv += (n, Replay(kinds, h[n], gone[n], sizeof(h[n])));
      leader += (n, 0);
      members += (n, c.lists[0]);
      up += (n, true);
      closed += (n, NOT_CLOSED);
      wrote += (n, n == 0);
      horizon += (n, 0);
      if (c.vacuum) { horizon[n] = sizeof(h[n]); }
      retain += (n, 0);
      rep += (n, default(map[int, int]));
      compared += (n, false);
      busy += (n, false);
      slice += (n, default(tSlice));
    }
    c.units = default(seq[tKind]);
    c.at = default(seq[int]);
  }

  fun Has(steps: seq[tStep], s: tStep): bool {
    var e: tStep;
    foreach (e in steps) { if (e == s) { return true; } }
    return false;
  }

  // A situation that a test case denies, to show that it can happen, or never does.
  fun Reach(what: string) {
    if (what in c.deny) { assert false, format("REACH {0}", what); }
  }

  // ===== What can happen next, and what it does =====

  fun Can(act: tAct, n: int) { can += (sizeof(can), (act = act, n = n)); }

  fun Offer() {
    var n: int;
    foreach (n in ids) {
      if (Leads(n)) { OfferLeader(n); } else { OfferFollower(n); }
      if (at == NOT_REPLACING && VacuumDoesSomething(n)) { Can(VACUUM, n); }
      if (MayStart(n)) { Can(START, n); }
      if (StopMatters(n)) { Can(STOP, n); }
      OfferFault(n);
    }
    if (at == NOT_REPLACING) {
      OfferCopies();
      OfferReplacing();
      OfferNewMembers();
    } else {
      OfferSteps3And4();
    }
  }

  fun Do(s: tStep) {
    var n: int;
    n = s.n;
    // So that a counterexample can be read.
    print format("STEP {0} {1} | up {2} histories {3} listed {4}", s.act, n, up, h, marks);
    if (s.act == COMMIT) { Commit(n); }
    else if (s.act == VACUUM) { Vacuum(n); }
    else if (s.act == PULL) { Pull(n); }
    else if (s.act == INGEST) { Ingest(n); }
    else if (s.act == COPY) { Copy(n); }
    else if (s.act == COPY_START) { CopyStart(n); }
    else if (s.act == COPY_FILE) { CopyFile(); }
    else if (s.act == COPY_OPEN) { CopyOpen(); }
    else if (s.act == COPY_QUIET) { c.quiet = c.quiet - 1; copying = false; Reach("copy given up"); }
    else if (s.act == START) { Start(n); }
    else if (s.act == COME_BACK) { Open(n, leader[n]); }
    else if (s.act == NEW_MEMBERS) { NewMembers(n); }
    else if (s.act == HAND_OVER) { Stop(cur); RestartNodes(); handing = n + 1; }
    else if (s.act == RESTART_NODES) { RestartNodes(); }
    else if (s.act == CHOOSE) { Choose(n); }
    else if (s.act == PROMOTE) { Promote(); }
    else if (s.act == SAVE_LIST) { SaveList(); }
    else if (s.act == NAME_LEADER) { Open(n, cur); }
    else if (s.act == STOP) { StopsByItself(n); }
    else if (s.act == SLICE_LOST) { c.losses = c.losses - 1; DropSlice(n); }
    else if (s.act == GO_BACK) { GoBack(); }
    else if (s.act == DISK_LOST) { c.disks = c.disks - 1; LoseDirectory(n); up[n] = n != cur; }
    else if (s.act == PROMOTE_FAILS || s.act == PROMOTE_FAILS_LATE) { PromoteFails(s.act == PROMOTE_FAILS_LATE); }
    else if (s.act == START_FAILS || s.act == START_FAILS_LATE) { StartFails(s.act == START_FAILS_LATE); }
    else if (s.act == REPAIRED) { failed -= (n); }
    else if (s.act == LIST_LOST) { c.listsLost = c.listsLost - 1; hand = default(seq[tMark]); at = STEP_4; }
    else if (s.act == OLD_DIRECTORY) { OldDirectory(n); }
    TwoLeaders();
  }

  // ===== What a node is =====

  // Its `durable_sequence()`.
  fun Pos(n: int): int { return sizeof(h[n]); }

  fun Marker(n: int, s: int): int { return MarkerAt(kinds, h[n], s); }

  fun Leads(n: int): bool {
    return n >= 0 && up[n] && dir[n] && closed[n] == NOT_CLOSED && leader[n] == n;
  }

  fun Follows(n: int): bool { return up[n] && dir[n] && closed[n] == NOT_CLOSED && leader[n] != n; }

  // "Only the leader answers."
  fun Answers(n: int): bool {
    return Leads(n) || (ANYONE_ANSWERS in c.rules && n >= 0 && Follows(n));
  }

  fun Append(n: int, kind: tKind) {
    var id: int;
    id = sizeof(kinds);
    kinds += (id, kind);
    h[n] += (Pos(n), id);
    kv[n] = Apply(kinds, kv[n], id, Pos(n), gone[n]);
  }

  // The process ends; the directory stays.
  fun Stop(n: int) {
    up[n] = false;
    closed[n] = NOT_CLOSED;
    wrote[n] = false;
    horizon[n] = 0;
    retain[n] = 0;
    rep[n] = default(map[int, int]);
    compared[n] = false;
    DropSlice(n);
    if (n == cur) { copying = false; }
    // Nobody is left to finish the copy it made or served.
    if (copy.phase > 0 && (copy.n == n || n == cur)) { AbandonCopy(); }
  }

  // The process starts anew, with this leader in its configuration.
  fun Open(n: int, to_: int) {
    var top: int;
    Stop(n);
    up[n] = true;
    leader[n] = to_;
    if (!dir[n]) { return; }
    // Recovery finds the highest sequence still on disk.
    top = Pos(n);
    while (top > 0 && Vanished(kinds, h[n], gone[n], top)) { top = top - 1; }
    assert top == Pos(n), format("F2 node {0} was at {1} and opens at {2}", n, Pos(n), top);
    if (c.vacuum) { horizon[n] = Pos(n); }
    // "The leader opens in `Mode::Follower` and calls `set_mode(Mode::Leader)`
    // before it answers anyone, itself included."
    if (to_ == n && !(MARKER_AT_FIRST_WRITE in c.rules)) {
      Append(n, MARK);
      wrote[n] = true;
    }
  }

  // What a node shows is its history up to its position, as if nothing had ever
  // been vacuumed.
  fun CheckContents(n: int) {
    var truth: tKv;
    truth = Replay(kinds, h[n], default(set[int]), Pos(n));
    if (kv[n] != truth) {
      assert false, format("F1 node {0} at {1} holds {2}, the history says {3}",
                           n, Pos(n), kv[n], truth);
    }
  }

  // ===== The leader =====

  fun OfferLeader(n: int) {
    if (sizeof(c.writes) > 0) { Can(COMMIT, n); }
  }

  // A commit(), from any node: the leader applies it with `sync = true`.
  fun Commit(n: int) {
    if (!wrote[n]) {
      Append(n, MARK);
      wrote[n] = true;
    }
    while (c.writes[0] == GAP) { Append(n, GAP); c.writes -= (0); }
    Append(n, c.writes[0]);
    c.writes -= (0);
  }

  // One slice, cut after its first unit that is still there: every position that
  // a longer one passes is then seen by a reader.
  fun SliceFor(l: int, p: int): tSlice {
    var s: int;
    s = p + 1;
    while (Vanished(kinds, h[l], gone[l], s)) { s = s + 1; }
    return (after = p, last = s, marker = Marker(l, p), gone = gone[l],
            retain = ToSend(l), h = Cut(h[l], s));
  }

  // "to the value the leader sends with each slice"
  fun ToSend(l: int): int {
    if (LEADER_SENDS_ITS_OWN in c.rules) { return Pos(l); }
    return RetainAfter(l);
  }

  // ===== A node that follows =====

  fun OfferFollower(n: int) {
    if (busy[n]) { Can(INGEST, n); }
    else if (PullDoesSomething(n)) { Can(PULL, n); }
  }

  fun PullDoesSomething(n: int): bool {
    var l: int;
    l = leader[n];
    if (at == NOT_REPLACING && Follows(n) && l >= 0 && l != cur && Follows(l)) {
      Reach("a node that does not lead is asked");
    }
    if (!Follows(n) || !Answers(l)) { return false; }
    if (sizeof(c.lists) > 1) {
      if (n in out && !(KEEP_DIRECTORY in c.rules) && n in members[l]) { return false; }
      if (!(n in members[l])) { return !(OUTSIDER_SERVED in c.rules) || Pos(n) != Pos(l); }
      if (members[n] != members[l] && !ListsCompared(n)) {
        return REFUSED_COUNTS in c.rules && !(n in rep[l] && rep[l][n] == Pos(n));
      }
    }
    if (Pos(n) != Pos(l) || l != cur) { return true; }
    if (c.vacuum && !(n in rep[l] && rep[l][n] == Pos(n))) { return true; }
    return Marker(n, Pos(n)) != Marker(l, Pos(n));
  }

  fun ListsCompared(n: int): bool {
    return NO_LIST_CHECK in c.rules || (LIST_ONCE in c.rules && compared[n]);
  }

  // PULL(position), or the question of catch_up(), which carries it too.
  fun Pull(n: int) {
    var l: int;
    var p: int;
    l = leader[n];
    p = Pos(n);
    if (!(OUTSIDER_SERVED in c.rules)) {
      // "A node outside `members` is refused, whatever it asks for, and closes
      // its `DB`".
      if (!(n in members[l])) {
        Reach("outsider refused");
        closed[n] = NOT_A_MEMBER;
        return;
      }
      // "Every `OPEN` and every pull carries a digest of the limits, the list of
      // members and the protocol version, and the leader refuses one that differs
      // from its own."
      if (members[n] != members[l] && !ListsCompared(n)) {
        rep[l][n] = p;  // PullDoesSomething lets this happen under REFUSED_COUNTS only
        return;
      }
    }
    // "A pull below what the same member has already reported is refused."
    if (c.vacuum && n in rep[l] && rep[l][n] > p && !(LOWER_SERVED in c.rules)) {
      Reach("a pull below the member's report");
      closed[n] = BELOW_ITS_REPORT;
      return;
    }
    // "The leader compares it with its own log first. A node ahead of the
    // leader, or with another marker at that sequence, is told it has forked."
    if ((p > Pos(l) && !(NO_AHEAD_CHECK in c.rules))
        || (p <= Pos(l) && !(NO_MARKER_CHECK in c.rules) && Marker(n, p) != Marker(l, p))) {
      // "A pull the leader refuses is not a report."
      if (REFUSED_COUNTS in c.rules && c.vacuum) { rep[l][n] = p; }
      Told(n);
      return;
    }
    compared[n] = LIST_ONCE in c.rules;
    // "it is also the node's report of what it holds"
    if (c.vacuum) { rep[l][n] = p; }
    if (p >= Pos(l)) {
      // Nothing above it: the pull waits. A catch_up() asked now succeeds, and
      // what this node does not hold it calls absent for good.
      assert IsPrefix(h[n], h[l]),
        format("F3 catch_up() succeeds on node {0}, which holds what its leader never had", n);
      assert IsPrefix(h[cur], h[n]),
        format("F7 catch_up() succeeds on node {0} at {1}, and the leader {2} is at {3}",
               n, Pos(n), cur, Pos(cur));
      return;
    }
    slice[n] = SliceFor(l, p);
    if (c.split) { busy[n] = true; } else { Ingest(n); }
  }

  // "which the node gives to `ingest`". The engine compares the markers once more.
  // After the leader's own comparison it has nothing to find, since a node has one
  // pull at a time.
  fun Ingest(n: int) {
    var sl: tSlice;
    var s: int;
    sl = slice[n];
    DropSlice(n);
    if (!up[leader[n]]) { Reach("slice applied after the leader stopped"); }
    assert IsPrefix(h[n], sl.h),
      format("F3 node {0} holds what its leader never had and is given more", n);
    assert sl.marker == Marker(n, sl.after), "F3 ingest refuses what the leader let pass";
    s = sl.after + 1;
    while (s <= sl.last) {
      // The full history grows by all of the leader's units; what the node
      // applies is what the slice still held.
      h[n] += (s - 1, sl.h[s - 1]);
      if (Op(s, 0) in sl.gone) { gone[n] += (Op(s, 0)); }
      if (Op(s, 1) in sl.gone) { gone[n] += (Op(s, 1)); }
      kv[n] = Apply(kinds, kv[n], h[n][s - 1], s, gone[n]);
      s = s + 1;
    }
    if (c.vacuum) { retain[n] = sl.retain; }
    CheckContents(n);
  }

  fun DropSlice(n: int) {
    busy[n] = false;
    slice[n] = default(tSlice);
  }

  // "A forked node stops." It closes its `DB`, and the operator has it copied again.
  fun Told(n: int) {
    assert replaced > 0, format("F3 node {0} is told it has forked, and no leader was replaced", n);
    if (Pos(n) > Pos(leader[n])) { Reach("forked node ahead told"); }
    if (OnlyMarkers(n)) { Reach("forked for a marker alone"); }
    closed[n] = FORKED;
  }

  fun OnlyMarkers(n: int): bool {
    var x: int;
    foreach (x in h[n]) {
      if (IsWrite(kinds[x]) && !Holds(h[leader[n]], x)) { return false; }
    }
    return true;
  }

  // ===== Vacuum, on any node =====

  // "On the leader, to the lowest position the other members have reported since
  // it started, in pulls it accepted. One that has not reported counts as 0".
  // "On the other nodes, to the value the leader sends with each slice, and 0
  // before the first one."
  fun RetainAfter(n: int): int {
    var m: int;
    var low: int;
    low = Pos(n);
    if (leader[n] != n) {
      if (FOLLOWER_VACUUMS_FREELY in c.rules) { return low; }
      if (FOLLOWER_FREE_AT_FIRST in c.rules && retain[n] == 0) { return low; }
      return retain[n];
    }
    if (LEADER_VACUUMS_FREELY in c.rules) { return low; }
    foreach (m in members[n]) {
      if (m != n) {
        if (m in rep[n]) {
          if (rep[n][m] < low) { low = rep[n][m]; }
        } else if (!(SILENT_IGNORED in c.rules)) {
          return 0;
        }
      }
    }
    return low;
  }

  fun AfterVacuum(n: int): set[int] {
    var r: int;
    r = RetainAfter(n);
    if (r == 0) { return gone[n]; }
    return Vacuumed(kinds, h[n], gone[n], r, horizon[n], VACUUM_DROPS_HIGHEST in c.rules);
  }

  // "`Node::vacuum` returns `false` there until the copy ends"
  fun VacuumDoesSomething(n: int): bool {
    if (!c.vacuum || !up[n] || !dir[n] || closed[n] != NOT_CLOSED) { return false; }
    if (n == cur && copying && !(VACUUM_DURING_COPY in c.rules)) { return false; }
    return AfterVacuum(n) != gone[n];
  }

  // Node::vacuum, wherever the application calls it.
  fun Vacuum(n: int) {
    var s: int;
    gone[n] = AfterVacuum(n);
    s = 1;
    while (s <= Pos(n)) {
      if (kinds[h[n][s - 1]] == DEL0 && Op(s, 0) in gone[n]) { Reach("tombstone dropped"); }
      s = s + 1;
    }
  }

  // ===== Copying the database to a node =====

  fun OfferCopies() {
    var n: int;
    foreach (n in ids) {
      if (StartsEmpty(n)) {
        if (c.slowCopy == 0) { Can(COPY, n); }
        // "Copy one node after another: until a copy is complete, the new
        // leader's disk may be the only one."
        else if (copy.phase == 0 && (!dir[n] || AllHaveOne() || COPIED_AT_ONCE in c.rules)) {
          Can(COPY_START, n);
        }
      }
      if (KEEP_DIRECTORY in c.rules && up[n] && closed[n] == NOT_A_MEMBER && Leads(cur) && n in members[cur]) {
        Can(COME_BACK, n);
      }
    }
    if (copy.phase == 1 || copy.phase == 2) { Can(COPY_FILE, copy.n); }
    if (copy.phase == 3 || (COPY_OPENS_EARLY in c.rules && copy.phase == 2)) { Can(COPY_OPEN, copy.n); }
    if (copying && c.quiet > 0) { Can(COPY_QUIET, copy.n); }
  }

  // The operator starts a node from an empty directory: it has none, it was told
  // that it forked, it was refused below its own report, it was asked in step 3
  // and did not count, or a leader's list lacked it for a time ("A directory that
  // was out of the cluster cannot come back").
  fun StartsEmpty(n: int): bool {
    if (n == cur || !Leads(cur) || !(n in members[cur])) { return false; }
    if (!up[n]) { return n in empty; }
    if (copy.phase > 0 && copy.n == n) { return false; }
    return !dir[n] || closed[n] == FORKED || closed[n] == BELOW_ITS_REPORT || n in empty
        || (n in out && !(KEEP_DIRECTORY in c.rules));
  }

  fun AllHaveOne(): bool {
    var n: int;
    foreach (n in members[cur]) { if (!dir[n]) { return false; } }
    return true;
  }

  fun Copy(n: int) {
    CountsAsNew(n);
    dir[n] = true;
    h[n] = h[cur];
    gone[n] = gone[cur];
    kv[n] = kv[cur];
    Copied(n);
  }

  // "A member that is copied again counts as new."
  fun CountsAsNew(n: int) {
    if (n in rep[cur]) {
      Reach("copied again under an old count");
      if (!(OLD_COUNT_KEPT in c.rules)) { rep[cur] -= (n); }
    }
  }

  fun Copied(n: int) {
    members[n] = members[cur];
    Open(n, cur);
    out -= (n);
    empty -= (n);
    CheckContents(n);
  }

  // "The leader takes a `create_manifest()` while no vacuum runs".
  fun CopyStart(n: int) {
    var k: tCopy;
    CountsAsNew(n);
    k = (n = n, phase = 1, h = h[cur], gone = gone[cur], gone1 = default(set[int]),
         gone2 = default(set[int]));
    if (kept && copy.n == n) {
      k.phase = 2;
      k.gone1 = copy.gone1;
    }
    if (dir[n]) { LoseDirectory(n); up[n] = true; }
    copy = k;
    copying = true;
  }

  fun InFile(g: set[int], file1: bool): set[int] {
    var part: set[int];
    var o: int;
    foreach (o in g) { if ((o / 2 <= c.slowCopy) == file1) { part += (o); } }
    return part;
  }

  // "a manifest's files must not be unlinked". A file that a vacuum has replaced
  // is not there any more, and the copy starts again.
  fun CopyFile() {
    var now: set[int];
    now = InFile(gone[cur], copy.phase == 1);
    if (now != InFile(copy.gone, copy.phase == 1)) {
      Reach("a file of the copy is gone");
      AbandonCopy();
      copying = false;
      return;
    }
    if (copy.phase == 1) { copy.gone1 = now; } else { copy.gone2 = now; }
    copy.phase = copy.phase + 1;
  }

  // "A copy that goes quiet is given up and starts again."
  fun AbandonCopy() {
    var k: tCopy;
    if (COPY_KEEPS_FILES in c.rules && copy.phase >= 2) {
      kept = true;
      k.n = copy.n;
      k.gone1 = copy.gone1;
    }
    copy = k;
  }

  // "renames it, and syncs the parent. Only then does it open the database".
  fun CopyOpen() {
    var n: int;
    var o: int;
    n = copy.n;
    dir[n] = true;
    h[n] = copy.h;
    gone[n] = copy.gone1;
    foreach (o in copy.gone2) { gone[n] += (o); }
    if (copy.phase == 2) { h[n] = Cut(copy.h, c.slowCopy); }
    kv[n] = Replay(kinds, h[n], gone[n], Pos(n));
    copy = default(tCopy);
    kept = false;
    copying = false;
    Copied(n);
  }

  // ===== The operator: starting nodes, and changing `members` =====

  fun MayStart(n: int): bool {
    if (up[n] || (NextStepIsClear() && !(at == STEP_4 && n == next))) { return false; }
    // "A leader refuses to open a directory with no data file in it."
    if (n == cur && at == NOT_REPLACING) { return !(n in failed) && (dir[n] || initialize); }
    // "Until step 5 gives it the new one, start it only to read it, as a
    // follower": RestartNodes() has taken its own name out of its configuration.
    if (leader[n] == n && !(OLD_LEADER_STARTS in c.rules)) { return false; }
    if (at != NOT_REPLACING) { return dir[n]; }
    // It matters to start a node with its configuration as it is only if it has
    // someone to ask, or somebody will read its position. Else step 5 does it.
    return leader[n] == cur || (!up[cur] && !fresh) || c.stale;
  }

  fun Start(n: int) {
    if (at == NOT_REPLACING && n == cur) {
      fresh = false;
      handing = 0;
      dir[n] = true;
    }
    if (at != NOT_REPLACING && n == cur) { Reach("a leader that was stopped is started to be read"); }
    Open(n, leader[n]);
    if (n == cur && Leads(n)) { ShowsAbsent(); }
  }

  // From now on a catch_up() may show that these writes do not exist.
  fun ShowsAbsent() {
    var x: int;
    x = 1;
    while (x < sizeof(kinds)) {
      if (IsWrite(kinds[x]) && !Holds(h[cur], x)) { absent += (x); }
      x = x + 1;
    }
  }

  // "Adding or removing a node changes `members` on every node. Any order is
  // safe". One change after the other, unless LISTS_OVERLAP.
  fun OfferNewMembers() {
    var n: int;
    if (sizeof(c.lists) < 2 || !Leads(cur)) { return; }
    foreach (n in ids) {
      if (up[n] && dir[n]
          && ((n in c.lists[list] && members[n] != c.lists[list])
              || (list + 1 < sizeof(c.lists) && (ListsAgree() || LISTS_OVERLAP in c.rules)
                  && members[n] == c.lists[list] && n in c.lists[list + 1] && cur in c.lists[list + 1]))) {
        Can(NEW_MEMBERS, n);
      }
    }
  }

  fun ListsAgree(): bool {
    var n: int;
    foreach (n in c.lists[list]) { if (members[n] != c.lists[list]) { return false; } }
    return true;
  }

  // The operator gives node n the newest list and restarts it.
  fun NewMembers(n: int) {
    if (members[n] == c.lists[list]) { list = list + 1; }
    members[n] = c.lists[list];
    Open(n, leader[n]);
    NoteOutsiders();
  }

  fun NoteOutsiders() {
    var n: int;
    foreach (n in ids) { if (dir[n] && !(n in members[cur])) { out += (n); } }
  }

  // ===== The operator: "Replacing the leader by hand" =====

  // A node is chosen, or its list is in hand. What other nodes start and stop
  // meanwhile has the same effect after the operator's next step, so it waits.
  fun NextStepIsClear(): bool { return at == LIST_IN_HAND || at == STEP_4; }

  fun OfferReplacing() {
    var n: int;
    // Step 1. "Stop the old leader, and make sure that it is stopped". "If the old
    // one is healthy, [...] wait until the node that will lead has reached its
    // `position()`."
    if (c.replaces > 0) {
      if (c.planned && Leads(cur)) {
        foreach (n in ids) {
          if (Follows(n) && leader[n] == cur
              && (HANDOVER_AT_ONCE in c.rules
                  || (Pos(n) == Pos(cur) && Marker(n, Pos(n)) == Marker(cur, Pos(n))))) {
            Can(HAND_OVER, n);
          }
        }
      }
      if ((!up[cur] && !(fresh && dir[cur])) || LEADER_NOT_STOPPED in c.rules) { Can(RESTART_NODES, cur); }
    }
    // Step 5. "Start every node with the new `leader`, the chosen node first and the
    // old leader too, as a follower." For the chosen node that is START. One that
    // starts from an empty directory is copied instead.
    if (Leads(cur)) {
      foreach (n in ids) {
        if (n != cur && leader[n] != cur && !(n in empty) && (dir[n] || n in members[cur])) {
          Can(NAME_LEADER, n);
        }
      }
    }
    if (unlisted) { Can(SAVE_LIST, cur); }
  }

  fun OfferSteps3And4() {
    var n: int;
    if (at == STEP_3) {
      GoodNodesCount();
      foreach (n in Choices()) { Can(CHOOSE, n); }
      foreach (n in failed) { Can(REPAIRED, n); }
    } else if (at == STEP_4) {
      // "If the promotion fails or the list is lost, promote the node again."
      if (Follows(next) && !(next in failed)) {
        Can(PROMOTE, next);
        if (c.fails > 0) { Can(PROMOTE_FAILS, next); Can(PROMOTE_FAILS_LATE, next); }
      } else {
        // "If the node cannot be promoted, [...] go back to step 3 with the old list
        // and the other nodes." Or it is repaired, or started, and promoted after all.
        Can(GO_BACK, next);
        if (next in failed) { Can(REPAIRED, next); }
      }
      // "It throws if the directory holds no data file".
      if (up[next] && !dir[next] && PROMOTE_EMPTY in c.rules) { Can(PROMOTE, next); }
    } else {
      Can(SAVE_LIST, next);
      if (c.listsLost > 0) { Can(LIST_LOST, next); }
      // Its disk is lost before the list is saved: "the old list still holds".
      if (!dir[next]) { Can(GO_BACK, next); }
    }
  }

  fun GoBack() {
    at = STEP_3;
    hand = default(seq[tMark]);
    next = 0;
    read = default(set[int]);
    counted = default(set[int]);
    nobody = false;
  }

  // Step 2. "Restart the nodes that were following it, their configuration
  // unchanged." A node that has closed its DB is started too, to be read.
  fun RestartNodes() {
    var n: int;
    c.replaces = c.replaces - 1;
    replaced = replaced + 1;
    at = STEP_3;
    if (!unlisted) {
      line = h[cur];
      if (!dir[cur]) { line = lost; }
    }
    // "start it only to read it, as a follower."
    if (!(OLD_LEADER_STARTS in c.rules) && !(LEADER_NOT_STOPPED in c.rules)) { leader[cur] = -1; }
    if (NO_RESTART in c.rules) { return; }
    foreach (n in ids) {
      if (n != cur && up[n] && closed[n] != BELOW_ITS_REPORT) { Open(n, leader[n]); }
    }
  }

  // A member that is up, and that step 3 may choose.
  fun InReach(n: int): bool {
    if (!Follows(n) || !(n in c.lists[list])) { return false; }
    // "If the node cannot be promoted, it does not count until it can be, even if it
    // can be read". The same for a leader that cannot be started, step 5.
    if (n in failed && !(FAILED_COUNTS in c.rules)) { return false; }
    return !(n in out) || KEEP_DIRECTORY in c.rules;
  }

  fun Counts(n: int): bool { return InReach(n) && !(n in leftOut) && CountsByTheList(n); }

  // "ask each node, for every marker in the list, to `wait()` for the position
  // `{marker.since_sequence, marker}`. One that answers `OtherHistory` is on an
  // abandoned history and does not count. `TimedOut` means that the node ends
  // before that marker. It counts if its `position().marker` is the last marker of
  // the list at or below its position, or if both have none there. [...] A node with
  // a note from step 4 still counts, and is not asked."
  fun CountsByTheList(n: int): bool {
    var m: tMark;
    var last: tMark;
    var timedOut: bool;
    if (n in notes && !(NOTED_ASKED in c.rules)) { return true; }
    foreach (m in marks) {
      if (Pos(n) < m.at) { timedOut = true; }
      else if (Marker(n, m.at) != m.id) { return false; }
      else if (m.at > last.at) { last = m; }
    }
    if (!timedOut || TIMED_OUT_COUNTS in c.rules) { return true; }
    if (TIMED_OUT_LEFT_OUT in c.rules || (NONE_LEFT_OUT in c.rules && last.id == 0)) { return false; }
    if (last.id == 0 && Marker(n, Pos(n)) == 0) { Reach("a node counts below every marker"); }
    return Marker(n, Pos(n)) == last.id;
  }

  // The nodes that count, less those that the check of the list leaves out.
  fun Counted(): set[int] {
    var in3: set[int];
    var n: int;
    foreach (n in ids) { if (Counts(n)) { in3 += (n); } }
    n = Differs(in3);
    while (n >= 0 && !(NO_PAIRS in c.rules)) {
      in3 -= (LeftOut(Highest(in3), n));
      n = Differs(in3);
    }
    return in3;
  }

  // "`wait()` on the chosen node for the position of every other node that counts."
  // One for which it answers OtherHistory, or -1.
  fun Differs(in3: set[int]): int {
    var n: int;
    var best: int;
    best = Highest(in3);
    foreach (n in in3) { if (Marker(best, Pos(n)) != Marker(n, Pos(n))) { return n; } }
    return -1;
  }

  // Of two nodes that count and differ, the one that is left out.
  fun LeftOut(a: int, b: int): int {
    // "If both have, leave out the one whose first note has the lower sequence."
    if (a in notes && b in notes) {
      Reach("two nodes with a note differ");
      if (LATEST_COMPARED in c.rules) { if (Pos(a) < Pos(b)) { return a; } return b; }
      if ((notes[a] < notes[b]) != (LOWER_KEPT in c.rules)) { return a; }
      return b;
    }
    // "If one of the two has a note, leave that one out."
    if (a in notes || b in notes) {
      Reach("a node with a note is left out");
      if ((a in notes) != (NOTED_KEPT in c.rules)) { return a; }
      return b;
    }
    // "Otherwise the list is not the last leader's. [...] the operator must find
    // out" which of the two was away. He is right, unless WRONG_ONE_OUT.
    Reach("two nodes that count differ, and neither has a note");
    if (OnTheListedHistory(a) == (WRONG_ONE_OUT in c.rules)) { return a; }
    return b;
  }

  fun Highest(in3: set[int]): int {
    var n: int;
    var best: int;
    best = -1;
    foreach (n in in3) {
      if (best < 0) { best = n; } else if (Pos(n) > Pos(best)) { best = n; }
    }
    return best;
  }

  // The nodes that the operator may promote now.
  fun Choices(): seq[int] {
    var in3: set[int];
    var may: seq[int];
    var n: int;
    in3 = Counted();
    foreach (n in in3) {
      // "take the one with the highest `position()`"
      if (ANY_NODE in c.rules || Pos(n) == Pos(Highest(in3))) { may += (0, n); }
    }
    if (sizeof(may) > 0 || NOBODY_ELSE in c.rules || OneWillComeBack()) { return may; }
    // "If no node counts, and none that does will come back, only abandoned
    // histories are left. Promote a node of one of them, also one that was taken out
    // of `members`".
    foreach (n in ids) {
      if (Follows(n) && !(n in failed)
          && !(OUTSIDERS_STAY_OUT in c.rules && (n in out || !(n in c.lists[list])))) { may += (0, n); }
    }
    return may;
  }

  fun OneWillComeBack(): bool {
    var n: int;
    if (GIVEN_UP_EARLY in c.rules) { return false; }
    foreach (n in c.lists[list]) {
      if (dir[n] && !up[n] && !(n in failed) && CountsByTheList(n)) { return true; }
    }
    return false;
  }

  // The rest of step 3. Who is asked are the nodes that are up at this moment.
  fun Choose(n: int) {
    var m: int;
    assert !(n in failed), format("F8 node {0} cannot be made leader, and is chosen again and again", n);
    counted = Counted();
    nobody = true;
    read = default(set[int]);
    foreach (m in ids) {
      if (InReach(m)) {
        read += (m);
        if (Counts(m)) {
          empty -= (m);
          if (!(m in revived)) {
            nobody = false;
            if (!OnTheListedHistory(m)) { Reach("a node counts that is on an abandoned history"); }
          }
        } else {
          Reach("a node does not count");
          // Step 5: "A node that was asked in step 3 and did not count starts from
          // an empty directory." Step 3: "Remove no directory yet."
          if (!(UNCOUNTED_KEPT in c.rules)) { empty += (m); }
          if (REMOVED_IN_STEP_3 in c.rules && m != n) { LoseDirectory(m); up[m] = true; }
        }
      }
    }
    empty -= (n);
    next = n;
    at = STEP_4;
  }

  // Step 4. "Note the chosen node and its `position()`, promote it".
  fun Promote() {
    CheckTheChosen();
    Note();
    if (next in parted) { Reach("a node is promoted twice"); }
    WriteMarker();
    hand = Markers(next);
    at = LIST_IN_HAND;
    if (OLD_LIST_DROPPED in c.rules) { marks = default(seq[tMark]); }
    if (SERVES_EARLY in c.rules) {
      TakesOver();
      unlisted = true;
      Start(cur);
    }
  }

  // A second note says nothing new: only the first one is read. For a node promoted
  // when no node counts: "That node gets no note in step 4: a node that counts may
  // still come back or be repaired, and must be chosen then."
  fun Note() {
    if (nobody) { revived += (next); }
    if (next in notes || (!(next in counted) && !(ABANDONED_NOTED in c.rules))) { return; }
    notes[next] = Pos(next);
  }

  // "`Node::promote` writes the marker that starts its history, and serves nobody."
  fun WriteMarker() {
    if (!(next in parted)) { parted[next] = Pos(next); }
    // "The marker must take the sequence right after the node's position."
    if (MARKER_LEAVES_GAP in c.rules) { Append(next, GAP); }
    Append(next, MARK);
  }

  // "Every change marker in this node's log, oldest first."
  fun Markers(n: int): seq[tMark] {
    var all: seq[tMark];
    var m: tMark;
    var s: int;
    s = 1;
    while (s <= Pos(n)) {
      if (kinds[h[n][s - 1]] == MARK) {
        m = (at = s, id = h[n][s - 1]);
        if (LAST_MARKER in c.rules) { all = default(seq[tMark]); }
        all += (sizeof(all), m);
      }
      s = s + 1;
    }
    return all;
  }

  // "replace the list with what that returns. [...] Save the list before step 5, and
  // drop all notes when it is saved."
  fun SaveList() {
    var m: tMark;
    if (ABANDONED_KEPT in c.rules) {
      foreach (m in marks) { if (!(m in hand)) { hand += (sizeof(hand), m); } }
    }
    if (OLD_LIST_BACK in c.rules) { before = marks; }
    if (!(NOT_LISTED in c.rules)) { marks = hand; }
    if (!unlisted) { TakesOver(); }
    unlisted = false;
    hand = default(seq[tMark]);
    if (!(NOTES_KEPT in c.rules)) { notes = default(map[int, int]); }
    parted = default(map[int, int]);
    revived = default(set[int]);
  }

  // From here on the operator goes by the promoted node. It leads once it has been
  // started, in step 5.
  fun TakesOver() {
    var x: int;
    var still: set[int];
    if (dir[next]) { lost = h[next]; }
    if (nobody) {
      Reach("an abandoned history leads");
      foreach (x in absent) {
        // "a write shown absent may come back."
        if (Holds(lost, x)) { Reach("a write shown absent comes back"); } else { still += (x); }
      }
      absent = still;
    }
    tookOverAt = sizeof(lost) - 1;
    if (next in parted) { tookOverAt = parted[next]; }
    if (dir[next]) { lost = default(seq[int]); }
    cur = next;
    Stop(cur);
    leader[cur] = cur;
    // A node that was out of `members` leads again with the list that names it.
    if (!(cur in c.lists[list])) {
      list = list - 1;
      members[cur] = c.lists[list];
    }
    out -= (cur);
    NoteOutsiders();
    at = NOT_REPLACING;
    fresh = true;
    next = 0;
    nobody = false;
    handing = 0;
    failed = default(set[int]);
    read = default(set[int]);
    counted = default(set[int]);
    if (!(SERVES_EARLY in c.rules)) { line = default(seq[int]); }
  }

  // ===== What step 3 must get right =====

  // The history of the last listed leader, as far as this node has it. The markers
  // of its own promotions, which nobody has followed, do not matter.
  fun OnTheListedHistory(n: int): bool {
    if (n in parted) { return IsPrefix(Cut(h[n], parted[n]), line); }
    return IsPrefix(h[n], line);
  }

  // "every good node still counts" (*How it is tested*).
  fun GoodNodesCount() {
    var n: int;
    if (UNCOUNTED_GOES_ON in c.rules) { return; }
    foreach (n in ids) {
      assert !(InReach(n) && OnTheListedHistory(n)) || Counts(n),
        format("F8 node {0} holds the last listed leader's history up to {1}, and does not count", n, Pos(n));
    }
  }

  fun CheckTheChosen() {
    var n: int;
    var x: int;
    // Any write a follower holds may be one whose commit() returned here = true on
    // it. "It survives if that node counts in step 3." And of a node with a note that
    // is left out: "It holds nothing that the other lacks."
    foreach (n in read) {
      if (n in counted || OnTheListedHistory(n)) {
        foreach (x in h[n]) {
          assert !IsWrite(kinds[x]) || Holds(h[next], x),
            format("F4 write {0} was on node {1}, asked in step 3, and node {2} is promoted without it", x, n, next);
        }
      }
    }
    if (!nobody) {
      foreach (x in absent) {
        assert !Holds(h[next], x),
          format("F5 catch_up() showed write {0} absent, and node {1} is promoted with it", x, next);
      }
    }
    if (handing > 0 && (handing - 1) in read && !(next in parted)) {
      assert Pos(next) == sizeof(line), format("F4 a planned handover lost a write of node {0}", cur);
      Reach("planned handover");
    }
    // "another replacement can lose it"
    foreach (x in Cut(line, tookOverAt)) {
      if (IsWrite(kinds[x]) && !Holds(h[next], x)) { Reach("a commit outlives one replacement and not the next"); }
    }
  }

  // A leader's own catch_up() returns at once.
  fun TwoLeaders() {
    var n: int;
    var x: int;
    if (at != NOT_REPLACING || !Leads(cur) || !(OLD_LEADER_STARTS in c.rules)) { return; }
    foreach (n in ids) {
      if (n != cur && Leads(n)) {
        foreach (x in h[cur]) {
          assert !IsWrite(kinds[x]) || Holds(h[n], x),
            format("F7 catch_up() succeeds on node {0}, which leads too and does not hold write {1} of leader {2}",
                   n, x, cur);
        }
      }
    }
  }

  // ===== What goes wrong =====

  fun OfferFault(n: int) {
    if (c.losses > 0 && busy[n]) { Can(SLICE_LOST, n); }
    if (c.disks > 0 && dir[n]) { Can(DISK_LOST, n); }
    if (c.fails > 0 && n == cur && fresh && at == NOT_REPLACING && dir[n] && !up[n]) {
      Can(START_FAILS, n);
      Can(START_FAILS_LATE, n);
    }
    if (c.restores > 0 && at == NOT_REPLACING && Follows(n) && Pos(n) > 2) { Can(OLD_DIRECTORY, n); }
  }

  // A node that waits for its new configuration does nothing: stopping it matters
  // only once the leader is gone. The chosen node may die before it has been started.
  fun StopMatters(n: int): bool {
    if (c.stops == 0) { return false; }
    if (n == cur && fresh) { return true; }
    if (!up[n] || (NextStepIsClear() && !(at == STEP_4 && n == next))) { return false; }
    return at != NOT_REPLACING || n == cur || leader[n] == cur || !up[cur];
  }

  fun StopsByItself(n: int) {
    c.stops = c.stops - 1;
    if (n == cur) { fresh = false; }
    Stop(n);
    if (at != NOT_REPLACING) { Reach("a node stops while the operator is at work"); }
    if (REPORTS_UNSYNCED in c.rules && leader[n] == cur && n != cur && Pos(n) > 2) {
      h[n] = Cut(h[n], 2);
      kv[n] = Replay(kinds, h[n], gone[n], Pos(n));
    }
  }

  fun LoseDirectory(n: int) {
    var m: int;
    if (at == LIST_IN_HAND && n == next) { Reach("a promoted node is lost before its list is saved"); }
    if ((at == NOT_REPLACING && n == cur) || (at == LIST_IN_HAND && n == next)) { lost = h[n]; }
    Stop(n);
    dir[n] = false;
    h[n] = default(seq[int]);
    gone[n] = default(set[int]);
    kv[n] = default(tKv);
    empty -= (n);
    // "A node whose directory is removed loses its note too."
    if (n in notes && !(NOTE_OUTLIVES_DISK in c.rules)) { notes -= (n); }
    if (n in parted) { parted -= (n); }
    revived -= (n);
    foreach (m in ids) { if (dir[m]) { return; } }
    assert false, "F9 no node has a database any more";
  }

  // The node cannot be promoted, for example on a full disk, but it can be read. "A
  // promotion that throws may have written its marker, so its note stays."
  fun PromoteFails(late: bool) {
    c.fails = c.fails - 1;
    if (!(NOTED_AFTERWARDS in c.rules)) { Note(); }
    if (late) { WriteMarker(); }
    failed += (next);
    if (REPAIRED_LEFT_OUT in c.rules) { leftOut += (next); }
  }

  // "If the chosen node cannot be started as leader, or the others cannot reach it,
  // go back to step 1 with the new list; it does not count until that is repaired."
  // One that the others cannot reach has started and written its marker, which is
  // the late case.
  fun StartFails(late: bool) {
    c.fails = c.fails - 1;
    if (late) { Append(cur, MARK); }
    failed += (cur);
    fresh = false;
    if (OLD_LIST_BACK in c.rules) { marks = before; }
  }

  // The directory is the one of an earlier day: a backup, or another machine
  // under the same id.
  fun OldDirectory(n: int) {
    c.restores = c.restores - 1;
    h[n] = Cut(h[n], 2);
    gone[n] = default(set[int]);
    kv[n] = Replay(kinds, h[n], gone[n], 2);
    Open(n, leader[n]);
  }

  // ===== At rest =====

  // Nothing is left to do and no fault is left to happen: every node that the
  // leader counts holds what the leader holds, and the operator is not left with a
  // database that he may not use.
  fun AtRest() {
    var n: int;
    if (at != NOT_REPLACING) {
      foreach (n in ids) {
        assert !dir[n], format("F8 nobody may be promoted any more, and node {0} has a whole database", n);
      }
      return;
    }
    if (!Leads(cur)) { return; }
    foreach (n in members[cur]) {
      assert up[n] && closed[n] == NOT_CLOSED && h[n] == h[cur] && kv[n] == kv[cur],
        format("F6 node {0} rests at {1}, its leader at {2}", n, Pos(n), Pos(cur));
    }
    if (replaced > 0) { Reach("all at rest after a replacement"); }
  }
}

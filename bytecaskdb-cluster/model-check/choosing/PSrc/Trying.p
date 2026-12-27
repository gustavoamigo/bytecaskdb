// SPDX-License-Identifier: MIT
// *Giving up on a leader* and steps 1 to 4 of *Choosing a leader*: does trying end?
//
// One machine holds the whole system and takes one step at a time. Time is a step of
// its own, the tick, and no two nodes compare a time: each counts the ticks since it
// saw something itself.
//
// Assumed, and set by a row of checks.txt:
// - A node that can go on takes a step within `prompt` ticks: it reads the record, gets
//   an answer from a node it reaches, or swaps the record.
// - A leader that has registered is heard by each node that it reaches within `gap`
//   ticks, and again within `gap` ticks of each time. Hearing.p shows what that takes.
// - A node that is named has registered its marker within `slow` ticks of learning it.
//   No chooser knows that number.
// - A swap answers Yes or No. An answer that is lost is a chooser that stops there.
//
// Any node that promised may be named: which log is the best is in the failover model.
// checks.txt has the properties, what T1 to T7 are, and what is not modelled.

event eStep;

enum tRule {
  AsWritten,
  // One rule removed or changed.
  FixedWait,         // the wait does not double
  RaisesUnnamed,     // a chooser that finds a term without a leader raises it at once
  UnnamedRunsOut,    // ... or when the wait for it is over
  RaisesAlone,       // a node raises the term without asking the others
  OldAnswersCount,   // what a member said to an earlier question still counts
  AsksOnlyIfMarked,  // it asks them only in a term that has its marker
  CountsInMemory,    // how many terms had no marker is what the chooser remembers
  WaitsSinceHeard,   // the wait is counted from when the chooser last heard a leader
  WaitsFromTerm,     // ... from when it first saw the term, not the name in it
  SilentAllAlong,    // a marker that a node finds in the record does not start the silence again
  SilentAtStart,     // a node that starts says at once that it has heard no leader
  RaisesIfItFails    // a named node whose promotion fails raises the term, and does not try again
}

type tSetup = (
  rule: tRule,
  deny: string,      // a situation the run must not reach, to show that it does
  nodes: int,
  timeout: int,      // leader_timeout
  prompt: int,
  gap: int,
  slow: int,
  most: int,         // the wait doubles up to this term without a marker, 7 in the text: 64 times
  cut: map[int, int],// pairs of nodes that do not reach each other
  begin: int,        // the run begins when node 0 has stopped, and this many terms had no marker
  crashes: int,      // nodes that stop
  restarts: int,     // of those, how many come back
  outage: int,       // for how many ticks a majority may be down
  only: string,      // "" or the one property that is checked
  misses: int,       // how often a node hears nothing for leader_timeout, and then does again
  bounces: int,      // how often a node that is not the leader restarts at once
  fold: bool,        // merge states that differ only in the nodes' names. The trace loses them
  calm: int          // for how many ticks after a leader has registered the run goes on
);

type tNode = (
  up: bool,
  term: int,         // the record as it read it last: the term,
  count: int,        // how many terms there are above the last one with a marker,
  leader: int,       // who is named, -1 for nobody,
  marked: bool,      // and whether the term has its marker
  seen: int,         // ticks since it first saw this leader, while there is no marker
  silent: int,       // ticks since it has heard a leader, up to leader_timeout
  due: int,          // ticks since it could have heard the leader again
  late: int,         // ticks for which it could have gone on and did not
  promised: seq[bool], // the promises it has got for this term
  agree: seq[bool],  // the members that have heard no leader either, by their last answers
  heard: int,        // how many members were hearing the leader then. Kept if c.misses
  busy: int,         // the named node: ticks since it began to get ready, -1 if it is not
  own: bool,         // RaisesUnnamed: it raised this term itself
  memory: int        // CountsInMemory
);

enum tDo { DoTick, DoRead, DoAskPromise, DoName, DoRegister, DoAskSilent, DoRaise, DoHear, DoCrash, DoRestart, DoBounce, DoFail, DoMiss }
type tStep = (what: tDo, node: int, other: int);

machine Trying {
  var c: tSetup;

  // The record: the term, how many there are above the last one with a marker, who is
  // named, -1 for nobody, and whether this term has its marker.
  var term: int;
  var count: int;
  var named: int;
  var marked: bool;

  var node: seq[tNode];
  var leads: int;     // the node that leads, -1 for none
  var crashes: int;
  var restarts: int;
  var bounces: int;
  var bounced: int;   // of those, since there was a leader
  var misses: int;
  var lost: int;      // nodes that have stopped since there was a leader, without that leader
  var back: int;      // nodes that have come back since then
  var raiser: int;    // who raised the term. Kept if c.deny
  var needed: int;    // which term without a marker the last leader registered in
  var out: int;       // ticks for which a majority was down
  var given: int;     // ticks that the named node has had to get ready
  var away: int;      // ticks since there was a leader
  var calm: int;      // ticks since that leader has registered
  var todo: seq[tStep];

  start state Running {
    entry (setup: tSetup) {
      var n: int; var x: tNode;
      c = setup;
      term = 1; named = 0; marked = true; leads = 0;
      if (c.begin > 0) { term = 1 + c.begin; count = c.begin; named = -1; marked = false; leads = -1; }
      while (n < c.nodes) {
        x = Fresh();
        x.silent = 0;   // each has just heard the leader
        if (c.begin > 0) { x.up = n > 0; x.promised[n] = true; x.silent = c.timeout; }
        node += (n, x);
        n = n + 1;
      }
      send this, eStep;
    }
    on eStep do {
      if (calm > c.calm) { return; }
      Possible();
      Take(todo[Pick(sizeof(todo))]);
      todo = default(seq[tStep]);
      if (c.fold) { Fold(); }
      send this, eStep;
    }
  }

  fun Is(r: tRule): bool { return c.rule == r; }
  fun Claims(p: string): bool { return c.only == "" || c.only == p; }
  fun Reach(what: string) { assert c.deny != what, what; }
  fun Can(what: tDo, n: int, other: int) { todo += (sizeof(todo), (what = what, node = n, other = other)); }

  fun Majority(): int { return c.nodes / 2 + 1; }
  fun Reaches(a: int, b: int): bool {
    return !(a in c.cut && c.cut[a] == b) && !(b in c.cut && c.cut[b] == a);
  }

  // =========================================================================
  // What a node knows.
  // =========================================================================

  fun Nobody(): seq[bool] {
    var s: seq[bool]; var n: int;
    while (n < c.nodes) { s += (n, false); n = n + 1; }
    return s;
  }

  // A node that starts: "a node reads the record before it sends or answers anything".
  fun Fresh(): tNode {
    var x: tNode;
    x.up = true; x.leader = -1; x.busy = -1;
    x.promised = Nobody(); x.agree = Nobody();
    x.term = term; x.count = count; x.leader = named; x.marked = marked;
    if (Is(CountsInMemory) && count > 0) { x.memory = 1; }
    if (Is(SilentAtStart)) { x.silent = c.timeout; }
    return x;
  }

  // Whether what node n knows is not the latest record.
  fun Behind(n: int): bool {
    return node[n].term != term || node[n].leader != named || node[n].marked != marked;
  }

  // Node n reads the record.
  fun Read(n: int) {
    if (node[n].term != term) {
      if (!Is(WaitsSinceHeard)) { node[n].seen = 0; }
      node[n].promised = Nobody();
      node[n].agree = Nobody();
      node[n].busy = -1;
      node[n].own = false;
      if (Is(CountsInMemory) && count > 0) { node[n].memory = node[n].memory + 1; } else { node[n].memory = 0; }
    }
    if (named != node[n].leader && !Is(WaitsFromTerm) && !Is(WaitsSinceHeard)) { node[n].seen = 0; }
    if (marked && node[n].term == term && !node[n].marked && node[n].leader >= 0 && node[n].seen >= WaitOf(n)) {
      Reach("a node that has waited long enough finds the marker");
    }
    if (marked && !(node[n].marked && node[n].term == term)) { FindsMarker(n); }
    node[n].term = term; node[n].count = count; node[n].leader = named; node[n].marked = marked;
    if (named >= 0) { node[n].promised = Nobody(); } else { node[n].promised[n] = true; }
    // "This is also how a node learns that it has been named."
    if (named == n && !marked && node[n].busy < 0) { node[n].busy = 0; }
  }

  // T1. The leader has answered nobody before it registered. So a node that finds the marker
  // counts from then, or it would give up a leader that has only just become ready.
  fun FindsMarker(n: int) {
    node[n].seen = 0; node[n].memory = 0;
    if (!Is(SilentAllAlong)) { node[n].silent = 0; node[n].agree = Nobody(); }
  }

  // "The wait is `leader_timeout` for the first term after one that has a marker, twice
  // that for the second, and so on to 64 times".
  fun Wait(terms: int): int {
    if (Is(FixedWait)) { return c.timeout; }
    return Doubled(terms);
  }
  fun Doubled(terms: int): int {
    var w: int; var i: int;
    w = c.timeout; i = 1;
    while (i < terms && i < c.most) { w = w * 2; i = i + 1; }
    return w;
  }
  fun WaitOf(n: int): int {
    if (Is(CountsInMemory)) { return Wait(node[n].memory); }
    return Wait(node[n].count);
  }

  // Whether node n would give up on what it knows of. "A node that has heard no leader for
  // `leader_timeout` asks the other members." In a term without a marker it waits longer,
  // and counts from when it first saw who is to lead (T2). A term without a leader is not
  // raised: there is nobody to give up, and any chooser can go on with it.
  fun GivesUp(n: int): bool {
    if (node[n].silent < c.timeout || leads == n) { return false; }
    if (node[n].marked) { return true; }
    if (node[n].leader < 0) {
      if (Is(RaisesUnnamed)) { return !node[n].own; }
      if (!Is(UnnamedRunsOut)) { return false; }
    }
    // P5
    if (Claims("P5") && node[n].term == term && !marked) {
      assert WaitOf(n) == Wait(count), "P5 two choosers do not wait for the same time";
    }
    return node[n].seen >= WaitOf(n);
  }

  fun Yes(s: seq[bool]): int {
    var n: int; var y: int;
    while (n < c.nodes) { if (s[n]) { y = y + 1; } n = n + 1; }
    return y;
  }

  // =========================================================================
  // The steps that are possible now.
  // =========================================================================

  fun Possible() {
    var n: int; var tick: bool; var before: int;
    tick = true;
    while (n < c.nodes) {
      if (node[n].up) {
        before = sizeof(todo);
        GoesOn(n);
        if (sizeof(todo) == before) { node[n].late = 0; }
        else if (node[n].late >= c.prompt) { tick = false; }
        if (node[n].busy >= 0) {
          Can(DoRegister, n, 0);
          if (Is(RaisesIfItFails)) { Can(DoFail, n, 0); }
          if (node[n].busy >= c.slow) { tick = false; }
        }
        if (Hears(n)) {
          if (node[n].due > 0) { Can(DoHear, n, 0); }
          if (node[n].due >= c.gap) { tick = false; }
          if (misses < c.misses && node[n].silent < c.timeout) { Can(DoMiss, n, 0); }
        }
        if (crashes < c.crashes && (UpNow() > Majority() || (out < c.outage && restarts < c.restarts))) { Can(DoCrash, n, 0); }
        if (bounces < c.bounces && n != named) { Can(DoBounce, n, 0); }
      } else if (restarts < c.restarts) { Can(DoRestart, n, 0); }
      n = n + 1;
    }
    if (UpNow() < Majority() && out >= c.outage) { tick = false; }
    if (tick) { Can(DoTick, 0, 0); }
  }

  fun UpNow(): int {
    var n: int; var up: int;
    while (n < c.nodes) { if (node[n].up) { up = up + 1; } n = n + 1; }
    return up;
  }

  // What node n does by itself, within c.prompt ticks.
  fun GoesOn(n: int) {
    // "A node that knows none reads the record again until it finds one, or a higher term."
    if (node[n].leader < 0 && Behind(n)) { Can(DoRead, n, 0); }
    else { Chooses(n); }
    // It may have its promises already, and not know that another chooser was first.
    if (node[n].leader < 0 && Behind(n) && Yes(node[n].promised) >= Majority()) { Can(DoName, n, 0); }
    if (GivesUp(n)) { AsksAndRaises(n); }
  }

  // Steps 2 to 4, in a term that has no leader: "it goes on with that term". A request in
  // a term that is over is refused, and changes nothing here.
  fun Chooses(n: int) {
    var x: int;
    if (node[n].leader >= 0 || node[n].term != term) { return; }
    if (Is(RaisesUnnamed) && !node[n].own) { return; }
    if (Yes(node[n].promised) >= Majority()) { Can(DoName, n, 0); return; }
    while (x < c.nodes) {
      if (node[x].up && Reaches(n, x) && !node[n].promised[x]) { Can(DoAskPromise, n, x); }
      x = x + 1;
    }
  }

  // Step 1. "A chooser that is a node first asks the others, and raises the term only if a
  // majority has not heard from the leader either."
  fun AsksAndRaises(n: int) {
    var x: int; var news: bool;
    // T1. It reads the record first. The text says so only of the change itself.
    if (Behind(n)) { Can(DoRead, n, 0); return; }
    if (Is(RaisesAlone) || (Is(AsksOnlyIfMarked) && !node[n].marked)
        || Yes(node[n].agree) >= Majority() - 1) { Can(DoRaise, n, 0); return; }
    while (x < c.nodes) {
      if (leads >= 0 && leads != x && node[x].up && node[x].silent < c.timeout) {
        Reach("a node that does not hear the leader asks one that does");
      }
      if (Asked(n, x) && !node[n].agree[x] && (node[x].term != node[n].term || SaysSilent(x))) { news = true; }
      x = x + 1;
    }
    if (news) { Can(DoAskSilent, n, 0); }   // asking again would change nothing
  }

  fun Asked(n: int, x: int): bool { return x != n && node[x].up && Reaches(n, x); }

  // One question to all the others, and their answers. T5: what was said before is forgotten.
  fun AskSilent(n: int) {
    var x: int;
    if (!Is(OldAnswersCount)) { node[n].agree = Nobody(); }
    if (c.misses > 0) { node[n].heard = HearsNow(); }
    while (x < c.nodes) {
      if (Asked(n, x)) {
        if (node[x].term > node[n].term) { Read(n); return; }
        if (node[x].term < node[n].term) { Read(x); }
        if (SaysSilent(x)) { node[n].agree[x] = true; }
      }
      x = x + 1;
    }
  }

  fun HearsNow(): int {
    var x: int; var hear: int;
    if (leads < 0) { return 0; }
    while (x < c.nodes) {
      if (node[x].up && (x == leads || (Reaches(x, leads) && (c.misses == 0 || node[x].silent < c.timeout)))) { hear = hear + 1; }
      x = x + 1;
    }
    return hear;
  }

  // T4: a node that has started counts from its own start.
  fun SaysSilent(x: int): bool { return node[x].silent >= c.timeout && leads != x; }

  // Whether the pulls of node n reach a leader that answers them.
  fun Hears(n: int): bool {
    return leads >= 0 && n != leads && Reaches(n, leads) && node[n].term == term && node[n].leader == leads;
  }

  // =========================================================================
  // The steps.
  // =========================================================================

  fun Take(s: tStep) {
    var n: int; var x: int; var t: tNode;
    n = s.node; x = s.other;
    if (!c.fold) {
      print format("STEP {0} node {1} {2} | record: term {3}, {4} without a marker, leader {5}, marker {6} | leads {7} | {8}",
                   s.what, n, x, term, count, named, marked, leads, node);
    }
    if (s.what == DoTick) { Tick(); return; }
    node[n].late = 0;
    if (s.what == DoRead) { Read(n); }
    // "A node adopts the term first, and only then reads its position and its markers."
    else if (s.what == DoAskPromise) {
      if (node[x].term != term) { Read(x); }
      node[n].promised[x] = true;
    }
    else if (s.what == DoName) { Name(n); }
    else if (s.what == DoRegister) { Register(n); }
    else if (s.what == DoAskSilent) { AskSilent(n); }
    else if (s.what == DoMiss) { misses = misses + 1; node[n].silent = c.timeout; node[n].due = 0; }
    else if (s.what == DoFail) { node[n].busy = -1; Raise(n); }
    else if (s.what == DoRaise) { Raise(n); }
    else if (s.what == DoHear) {
      if (!node[n].marked) { FindsMarker(n); node[n].marked = true; node[n].count = 0; }
      node[n].silent = 0; node[n].due = 0; node[n].agree = Nobody();
      if (Is(WaitsSinceHeard)) { node[n].seen = 0; }
    }
    else if (s.what == DoCrash) {
      crashes = crashes + 1;
      if (leads == n) { leads = -1; calm = 0; } else if (leads < 0) { lost = lost + 1; }
      t = Fresh(); t.up = false; t.term = 0; t.leader = 0; t.count = 0; t.marked = false; t.memory = 0;
      node[n] = t;
    }
    else if (s.what == DoBounce) { Starts(n); bounces = bounces + 1; if (leads < 0) { bounced = bounced + 1; } }
    else { Starts(n); restarts = restarts + 1; if (leads < 0) { back = back + 1; } }
  }

  // "A node that was named and has registered nothing may start again at step 1, after a
  // restart too." So does one whose promotion failed (T3): what it needs to be ready is the
  // time of all its tries. One that has registered leads no more in that term.
  fun Starts(n: int) {
    node[n] = Fresh();
    if (named < 0) { node[n].promised[n] = true; }
    if (named == n && !marked) { node[n].busy = 0; }
  }

  // "Allowed when" "the term has no leader", and only to the record just read.
  fun Name(n: int) {
    var x: int; var who: seq[int];
    if (Behind(n)) { Reach("a chooser names too late"); Read(n); return; }
    while (x < c.nodes) { if (node[n].promised[x]) { who += (sizeof(who), x); } x = x + 1; }
    if (c.deny != "" && !node[raiser].up) { Reach("a chooser goes on after the one that raised the term has stopped"); }
    named = who[Which(sizeof(who))]; given = 0;
    Read(n);
  }

  fun Register(n: int) {
    node[n].busy = -1;
    if (term != node[n].term) { Reach("a leader is ready after the term was raised"); Read(n); return; }
    if (count > 1) { Reach("a leader that needs long registers in a later term"); }
    marked = true; needed = count; count = 0;
    leads = n; lost = 0; back = 0; bounced = 0; away = 0; calm = 0;
    Read(n);
    node[n].silent = 0;
  }

  // "Raise", to the record just read. If it has changed, the swap is refused.
  fun Raise(n: int) {
    if (Behind(n)) { Read(n); return; }
    // P2
    if (leads >= 0) {
      assert !Claims("P2") || HearsNow() < Majority() || (c.misses > 0 && node[n].heard < Majority()),
        "P2 a leader that a majority hears is replaced";
      leads = -1; calm = 0;
      if (c.misses > 0) {   // rightly replaced, and the run ends
        Reach("a leader is replaced that three of five do not hear at the same time");
        calm = c.calm + 1;
        return;
      }
    }
    if (named >= 0 && !marked && !node[named].up) { Reach("a node that stopped before it was ready is given up"); }
    // P4
    if (Claims("P4") && named >= 0 && !marked && node[named].up && !Is(RaisesIfItFails)) {
      assert given >= Wait(count) - Slack(), format("P4 a node that was named {0} ticks ago is replaced", given);
    }
    term = term + 1; count = count + 1; named = -1; marked = false; given = 0;
    if (c.deny != "") { raiser = n; }
    if (count == Most()) { Reach("the last term that P1 allows"); }
    // P1
    assert !Claims("P1") || count <= Most(), format("P1 term {0} in a row without a marker", count);
    Read(n);
    if (Is(RaisesUnnamed)) { node[n].own = true; }
  }

  // Whether a wait runs at node n.
  fun Counts(n: int): bool {
    if (Is(WaitsSinceHeard)) { return leads != n; }
    if (node[n].marked) { return false; }
    return node[n].leader >= 0 || Is(WaitsFromTerm) || Is(UnnamedRunsOut);
  }

  fun Tick() {
    var n: int;
    while (n < c.nodes) {
      if (node[n].up) {
        if (Counts(n) && node[n].seen < Wait(c.most)) { node[n].seen = node[n].seen + 1; }
        if (leads == n) { node[n].silent = 0; }
        else if (node[n].silent < c.timeout) { node[n].silent = node[n].silent + 1; }
        if (node[n].busy >= 0) { node[n].busy = node[n].busy + 1; }
        if (Hears(n)) { node[n].due = node[n].due + 1; } else { node[n].due = 0; }
        if (node[n].late < c.prompt) { node[n].late = node[n].late + 1; }
      }
      n = n + 1;
    }
    if (leads >= 0) { calm = calm + 1; }
    else if (UpNow() >= Majority()) {
      if (named >= 0 && given < Wait(count)) { given = given + 1; }
      away = away + 1;
      assert !Claims("P3") || away <= Longest(), format("P3 no leader for {0} ticks", away);
    }
    else { out = out + 1; }
  }

  // =========================================================================
  // The properties.
  // =========================================================================

  // P1. The first term whose wait is longer than what the named node takes to learn of it
  // and to be ready gets a marker, and each node that stops may cost one term more.
  fun Enough(): int {
    var k: int;
    k = 1;
    while (k < c.most && Doubled(k) <= Slack() + c.prompt + c.slow) { k = k + 1; }
    return k;
  }
  // To ask for the promises, to name the best, and for that one to learn it.
  fun Naming(): int { return (Majority() + 1) * c.prompt; }
  // T2: counted from when the chooser saw the term, naming is a part of the wait.
  fun Slack(): int { if (Is(WaitsFromTerm)) { return Naming(); } return 0; }
  fun Most(): int { return Enough() + lost; }

  // P3. A leader may stop as soon as it has registered. A node that waits for it then reads
  // the record when its wait is over, finds the marker, and counts leader_timeout from
  // there. Then the waits of all terms but the last, with what it takes to ask
  // and to raise after each. Then the last one. A node that starts again has heard a
  // leader for leader_timeout, for all it knows.
  fun Longest(): int {
    var k: int; var t: int;
    t = Doubled(needed) + c.timeout + (Majority() + 1) * c.prompt; k = 1;
    while (k < Most()) { t = t + Naming() + Doubled(k) + (Majority() + 1) * c.prompt; k = k + 1; }
    return t + Naming() + c.slow + (back + bounced) * c.timeout;
  }

  // =========================================================================
  // For the checker only.
  // =========================================================================

  // The checker allows 250 options for one place in the source along a schedule, so each
  // tick has its own.
  fun Pick(n: int): int {
    var place: int;
    if (n == 1) { return 0; }
    place = away + calm + out;
    place = place - place / 32 * 32;
    if (place < 16) {
      if (place < 8) {
        if (place < 4) {
          if (place < 2) {
            if (place < 1) { return choose(n); }
            return choose(n);
          }
          if (place < 3) { return choose(n); }
          return choose(n);
        }
        if (place < 6) {
          if (place < 5) { return choose(n); }
          return choose(n);
        }
        if (place < 7) { return choose(n); }
        return choose(n);
      }
      if (place < 12) {
        if (place < 10) {
          if (place < 9) { return choose(n); }
          return choose(n);
        }
        if (place < 11) { return choose(n); }
        return choose(n);
      }
      if (place < 14) {
        if (place < 13) { return choose(n); }
        return choose(n);
      }
      if (place < 15) { return choose(n); }
      return choose(n);
    }
    if (place < 24) {
      if (place < 20) {
        if (place < 18) {
          if (place < 17) { return choose(n); }
          return choose(n);
        }
        if (place < 19) { return choose(n); }
        return choose(n);
      }
      if (place < 22) {
        if (place < 21) { return choose(n); }
        return choose(n);
      }
      if (place < 23) { return choose(n); }
      return choose(n);
    }
    if (place < 28) {
      if (place < 26) {
        if (place < 25) { return choose(n); }
        return choose(n);
      }
      if (place < 27) { return choose(n); }
      return choose(n);
    }
    if (place < 30) {
      if (place < 29) { return choose(n); }
      return choose(n);
    }
    if (place < 31) { return choose(n); }
    return choose(n);
  }

  fun Which(n: int): int { return choose(n); }

  // Nodes that differ in nothing but their name change places, so that such states are
  // one. A node that does not reach every other one keeps its place.
  fun Fold() {
    var i: int; var n: int;
    while (i < c.nodes - 1) {
      n = 0;
      while (n < c.nodes - 1 - i) {
        if (Alike(n) && Alike(n + 1) && Key(n) < Key(n + 1)) { Swap(n, n + 1); }
        n = n + 1;
      }
      i = i + 1;
    }
  }

  fun Alike(n: int): bool { return !(n in c.cut) && !(n in values(c.cut)); }

  fun Key(n: int): int {
    var x: tNode; var k: int;
    x = node[n];
    if (!x.up) { return 0; }
    k = 1 + x.seen;
    k = k * 7 + x.silent;
    k = k * 7 + x.due;
    k = k * 3 + x.late;
    k = k * 40 + x.busy + 1;
    k = k * 5 + Yes(x.promised);
    k = k * 5 + Yes(x.agree);
    k = k * 7 + x.heard;
    k = k * 5 + term - x.term;
    if (x.marked) { k = k + 1000003; }
    if (x.leader < 0) { k = k + 2000003; }
    if (named == n) { k = k + 4000037; }
    if (leads == n) { k = k + 8000009; }
    return k * 8 + x.memory;
  }

  fun Other(n: int, a: int, b: int): int {
    if (n == a) { return b; }
    if (n == b) { return a; }
    return n;
  }

  fun Swap(a: int, b: int) {
    var x: tNode; var n: int; var y: bool;
    x = node[a]; node[a] = node[b]; node[b] = x;
    named = Other(named, a, b); leads = Other(leads, a, b);
    while (n < c.nodes) {
      node[n].leader = Other(node[n].leader, a, b);
      y = node[n].promised[a]; node[n].promised[a] = node[n].promised[b]; node[n].promised[b] = y;
      y = node[n].agree[a]; node[n].agree[a] = node[n].agree[b]; node[n].agree[b] = y;
      n = n + 1;
    }
  }
}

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
// - A pull of a node reaches its leader within `gap` ticks, and again within `gap` ticks of
//   each time, and is answered then or not at all. Hearing.p shows what that takes.
// - A node that is named has registered its marker within `slow` ticks of learning it.
//   No chooser knows that number.
// - A swap answers Yes or No. An answer that is lost is a chooser that stops there.
//
// Any node that promised and says that it can lead may be named: which log is the best is in
// the failover model. checks.txt has the properties, and what is not modelled.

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
  RaisesIfItFails,   // a named node whose promotion fails raises the term, and does not try again
  OnlySlicesCount,   // a refusal and a part of a copy do not count as hearing the leader
  AnswersThoughAlone,// a leader that has had requests of no majority goes on answering
  NeverReads,        // a leader does not read the record
  WaitsAfterRestart, // a leader that restarts waits and asks like any other node
  RestartedCounts,   // ... and its refusals count as hearing it
  NotReadyCounts,    // a refusal of a leader that has not registered counts as hearing it
  SaysItLeads,       // a leader that most nodes cannot reach says that it leads when it is asked
  OthersAtOnce,      // any node that sees a term without a leader goes on with it at once
  OthersNever,       // ... or only the one that raised it, at any time
  PartsNoRequests,   // a request for a part of a copy does not count for reaching a majority
  SilentFromStart,   // a leader that registers answers nobody until a majority has pulled
  AskersTimeout,     // a node is asked for the leader_timeout of the one that asks, not its own
  AnyInATie,         // a chooser that ties with the best names any of them, not itself
  NamesItAtOnce,     // a node that cannot lead is named before the others were asked
  CountsByItsOwn,    // a leader counts every member by its own leader_timeout
  TakesPlansAlone    // a leader takes plans for leader_timeout after it has registered
}

type tSetup = (
  rule: tRule,
  deny: string,      // a situation the run must not reach, to show that it does
  nodes: int,
  timeout: int,      // leader_timeout
  own: map[int, int],// nodes that have another one
  prompt: int,
  gap: int,          // of a node with `timeout`. With another one it changes with it
  loses: bool,       // a message is lost at times, so a node with a longer leader_timeout than its
                     // leader pulls within the gap of its own one
  slow: int,
  most: int,         // the wait doubles up to this term without a marker, 7 in the text: 64 times
  cut: map[int, int],// pairs of nodes that do not reach each other
  heals: bool,       // they do again from some time on
  begin: int,        // the run begins when node 0 has stopped, and this many terms had no marker
  crashes: int,      // nodes that stop
  restarts: int,     // of those, how many come back
  outage: int,       // for how many ticks a majority may be down
  only: string,      // "" or the one property that is checked
  misses: int,       // how often a node hears nothing for leader_timeout, and then does again
  firm: bool,        // node 0 does not stop and does not restart
  bounces: int,      // how often a node restarts at once
  orders: int,       // how often an orchestrator raises the term of a leader, and does nothing else
  copied: set[int],  // nodes that are being copied all the time
  broken: int,       // a node whose promotion always fails, -1 for none
  mends: bool,       // ... until it is named again, after the others have raised the term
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
  silent: int,       // ticks since it has heard a leader, up to its leader_timeout
  due: int,          // ticks since it could have pulled again
  late: int,         // ticks for which it could have gone on and did not
  promised: seq[bool], // the promises it has got for this term
  agree: seq[bool],  // the members that have heard no leader either, by their last answers
  heard: int,        // how many members were hearing the leader then. Kept if c.misses
  busy: int,         // the named node: ticks since it began to get ready, -1 if it is not
  again: bool,       // it has restarted, and leads this term by the record
  failed: bool,      // its last promotion failed
  waits: int,        // the chooser: ticks for which it has asked the members that did not promise
  all: bool,         // it holds all that the last leader has, so no log is better
  raised: bool,      // it raised this term itself, and has not restarted
  memory: int        // CountsInMemory
);

enum tDo { DoTick, DoRead, DoAskPromise, DoName, DoRegister, DoAskSilent, DoRaise, DoPull, DoCrash, DoRestart, DoBounce, DoFail, DoMiss, DoOrder, DoHeal }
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
  var leads: int;     // the node that leads, -1 for none. If the term was raised, until it knows
  var asked: seq[int];// for that leader: ticks since a pull of each node, up to Counted()
  var known: seq[bool];// ... and whether it has had one, so that it knows the node's leader_timeout
  var stale: int;     // ticks since its term was raised
  var early: bool;    // no majority reaches it in this term, so it takes no plan
  var well: int;      // ticks since the pulls of a majority reach it
  var parted: bool;   // links were down, and a majority may not have heard this leader for long
  var links: bool;    // they are back
  var mended: bool;   // the promotion of c.broken does not fail any more
  var orders: int;
  var crashes: int;
  var restarts: int;
  var bounces: int;
  var bounced: int;   // of those, since a leader worked
  var misses: int;
  var lost: int;      // nodes that have stopped since a leader worked, without that leader
  var back: int;      // nodes that have come back since then
  var raiser: int;    // who raised the term. Kept if c.deny
  var needed: int;    // which term without a marker the last leader registered in
  var out: int;       // ticks for which a majority was down
  var given: int;     // ticks that the named node has had to get ready
  var away: int;      // ticks since a leader worked
  var calm: int;      // ticks since that leader has registered
  var todo: seq[tStep];

  start state Running {
    entry (setup: tSetup) {
      var n: int; var x: tNode;
      c = setup;
      term = 1; named = 0; marked = true; leads = 0;
      if (c.begin > 0) { term = 1 + c.begin; count = c.begin; named = -1; marked = false; leads = -1; }
      while (n < c.nodes) {
        x = Fresh(n);
        x.silent = 0;   // each has just heard the leader
        if (c.begin > 0) { x.up = n > 0; x.promised[n] = true; x.silent = T(n); }
        node += (n, x);
        asked += (n, 0); known += (n, true);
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
    if (links) { return true; }
    return !(a in c.cut && c.cut[a] == b) && !(b in c.cut && c.cut[b] == a);
  }

  // The leader_timeout of node n.
  fun T(n: int): int {
    if (n in c.own) { return c.own[n]; }
    return c.timeout;
  }
  // "The pull carries the setting of its node, and the shorter one of the two is used."
  fun Gap(n: int): int {
    if (leads >= 0 && T(leads) < T(n) && !c.loses) { return c.gap * T(leads) / c.timeout; }
    return c.gap * T(n) / c.timeout;
  }
  // Each node has pulled within this time.
  fun Quiet(): int { return c.gap * Longer() / c.timeout; }
  fun Longer(): int {
    var n: int; var t: int;
    t = c.timeout;
    foreach (n in keys(c.own)) { if (c.own[n] > t) { t = c.own[n]; } }
    return t;
  }
  fun Shorter(): int {
    var n: int; var t: int;
    t = c.timeout;
    foreach (n in keys(c.own)) { if (c.own[n] < t) { t = c.own[n]; } }
    return t;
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
  fun Fresh(n: int): tNode {
    var x: tNode;
    x.up = true; x.leader = -1; x.busy = -1;
    x.promised = Nobody(); x.agree = Nobody();
    x.term = term; x.count = count; x.leader = named; x.marked = marked;
    if (Is(CountsInMemory) && count > 0) { x.memory = 1; }
    if (Is(SilentAtStart)) { x.silent = T(n); }
    return x;
  }

  // Whether what node n knows is not the latest record.
  fun Behind(n: int): bool {
    return node[n].term != term || node[n].leader != named || node[n].marked != marked;
  }

  // Node n reads the record.
  fun Read(n: int) {
    if (node[n].term != term) {
      // "If the term is higher, it steps down, and its answers tell the others."
      if (leads == n) {
        node[n].silent = 0;
        NoLeader();
      }
      if (!Is(WaitsSinceHeard)) { node[n].seen = 0; }
      node[n].promised = Nobody();
      node[n].agree = Nobody();
      node[n].busy = -1;
      node[n].waits = 0;
      node[n].raised = false;
      node[n].again = false;
      if (Is(CountsInMemory) && count > 0) { node[n].memory = node[n].memory + 1; } else { node[n].memory = 0; }
    }
    if (named != node[n].leader && !Is(WaitsFromTerm) && !Is(WaitsSinceHeard)) { node[n].seen = 0; }
    if (marked && node[n].term == term && !node[n].marked && node[n].leader >= 0 && node[n].seen >= WaitOf(n)) {
      Reach("a node that has waited long enough finds the marker");
    }
    if (marked && !(node[n].marked && node[n].term == term)) { FindsMarker(n); }
    node[n].term = term; node[n].count = count; node[n].leader = named; node[n].marked = marked;
    if (named >= 0) { node[n].promised = Nobody(); node[n].waits = 0; } else { node[n].promised[n] = true; }
    // "This is also how a node learns that it has been named."
    if (named == n && !marked && node[n].busy < 0) {
      node[n].busy = 0;
      if (c.mends && node[n].failed) { mended = true; }
    }
  }

  // "If the leader has only now registered, it goes on counting from there."
  fun FindsMarker(n: int) {
    node[n].seen = 0; node[n].memory = 0;
    if (!Is(SilentAllAlong)) { node[n].silent = 0; node[n].agree = Nobody(); }
  }

  // "the wait is twice as long each time", "and so on to 64 times".
  fun Wait(n: int, terms: int): int {
    if (Is(FixedWait)) { return T(n); }
    return Doubled(T(n), terms);
  }
  fun Doubled(first: int, terms: int): int {
    var w: int; var i: int;
    w = first; i = 1;
    while (i < terms && i < c.most) { w = w * 2; i = i + 1; }
    return w;
  }
  fun WaitOf(n: int): int {
    if (Is(CountsInMemory)) { return Wait(n, node[n].memory); }
    return Wait(n, node[n].count);
  }

  // Whether node n would give up on what it knows of. "When `leader_timeout` has passed it
  // reads the record." In a term without a marker it waits longer: "It counts from when the
  // chooser first saw who is named." "A term that has no leader is not raised: there is nobody
  // to give up, and promises are as good later as at once."
  fun GivesUp(n: int): bool {
    if (node[n].silent < T(n) || leads == n) { return false; }
    if (node[n].marked) { return true; }
    if (node[n].leader < 0) {
      if (Is(RaisesUnnamed)) { return !node[n].raised; }
      if (!Is(UnnamedRunsOut)) { return false; }
    }
    // P5
    if (Claims("P5") && node[n].term == term && !marked) {
      assert WaitOf(n) == Wait(n, count), "P5 the wait of a chooser is not that of its term";
    }
    return node[n].seen >= WaitOf(n);
  }

  fun Yes(s: seq[bool]): int {
    var n: int; var y: int;
    while (n < c.nodes) { if (s[n]) { y = y + 1; } n = n + 1; }
    return y;
  }

  // =========================================================================
  // Who hears whom.
  // =========================================================================

  // Whether the leader's term was raised, and it does not know it yet.
  fun Over(): bool { return leads >= 0 && node[leads].term != term; }

  // Whether the pulls of node n reach the leader of its term.
  fun Pulls(n: int): bool {
    return leads >= 0 && n != leads && Reaches(n, leads) && node[n].term == node[leads].term && node[n].leader == leads;
  }

  // An answer counts if the leader gave it "while it led: registered, and not stepped down".
  // Whether one that does not lead gives node n an answer that counts all the same.
  fun Refuses(n: int): bool {
    var l: int;
    l = node[n].leader;
    if (l < 0 || l == n || l == leads || !Reaches(n, l) || !node[l].up || node[l].term != node[n].term) { return false; }
    return (Is(RestartedCounts) && node[l].again) || (Is(NotReadyCounts) && node[l].busy >= 0);
  }

  // How long a leader counts node n after a pull. "A leader reaches a majority if so many
  // members, itself counted, have pulled or asked for a part of a copy, or had a pull waiting,
  // within the last `leader_timeout`: for each the setting that its pull carries." "A new leader
  // answers pulls for `leader_timeout` after it has registered": its own one, for a node that has
  // not pulled yet. That a refused pull tells it the setting too is in Hearing.p only.
  fun Counted(n: int): int {
    if (Is(CountsByItsOwn) || !known[n]) { return T(leads); }
    return T(n);
  }

  // "In two cases it answers no pull and sends no part of a copy", here "while it does not
  // reach a majority."
  fun Withholds(): bool {
    var n: int; var have: int;
    while (n < c.nodes) {
      if (n == leads || asked[n] < Counted(n)) { have = have + 1; }
      n = n + 1;
    }
    return have < Majority();
  }

  // How many nodes that are up reach node l, itself included.
  fun Reached(l: int): int {
    var n: int; var have: int;
    while (n < c.nodes) { if (node[n].up && (n == l || Reaches(n, l))) { have = have + 1; } n = n + 1; }
    return have;
  }
  // Whether there is a leader that can commit.
  fun Works(): bool { return leads >= 0 && !Over() && Reached(leads) >= Majority(); }
  fun Worked() { away = 0; lost = 0; back = 0; bounced = 0; }
  // Whether there could be one.
  fun CanGoOn(): bool {
    var n: int;
    while (n < c.nodes) { if (node[n].up && Reached(n) >= Majority()) { return true; } n = n + 1; }
    return false;
  }
  fun UpNow(): int {
    var n: int; var up: int;
    while (n < c.nodes) { if (node[n].up) { up = up + 1; } n = n + 1; }
    return up;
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
        // Whether a node that cannot lead ranks best alone is not modelled, so a chooser may wait
        // for the others, and need not.
        if (sizeof(todo) == before || Waits(n)) { node[n].late = 0; }
        else if (node[n].late >= c.prompt) { tick = false; }
        if (node[n].busy >= 0) {
          if (n == c.broken && !mended) { if (!node[n].failed) { Can(DoFail, n, 0); tick = false; } }
          else {
            Can(DoRegister, n, 0);
            if (Is(RaisesIfItFails)) { Can(DoFail, n, 0); }
            if (node[n].busy >= c.slow) { tick = false; }
          }
        }
        if (Pulls(n) || Refuses(n)) {
          if (node[n].due > 0) { Can(DoPull, n, 0); }
          if (node[n].due >= Gap(n)) { tick = false; }
          if (misses < c.misses && node[n].silent < T(n)) { Can(DoMiss, n, 0); }
        }
        if (c.firm && n == 0) { n = n + 1; continue; }
        if (crashes < c.crashes && (UpNow() > Majority() || (out < c.outage && restarts < c.restarts))) { Can(DoCrash, n, 0); }
        if (bounces < c.bounces && (n != named || marked)) { Can(DoBounce, n, 0); }
      } else if (restarts < c.restarts) { Can(DoRestart, n, 0); }
      n = n + 1;
    }
    // "A leader reads the record every `leader_timeout`". At any time until then, since the
    // term may be raised at any time after the last read.
    if (Over() && !Is(NeverReads)) {
      Can(DoRead, leads, 0);
      if (stale >= T(leads)) { tick = false; }
    }
    if (Works() && orders < c.orders) { Can(DoOrder, 0, 0); }
    if (c.heals && !links) { Can(DoHeal, 0, 0); }
    if (UpNow() < Majority() && out >= c.outage) { tick = false; }
    if (tick) { Can(DoTick, 0, 0); }
  }

  // What node n does by itself, within c.prompt ticks.
  fun GoesOn(n: int) {
    // "A node that knows none reads the record again until it finds one, or a higher term."
    if (node[n].leader < 0 && Behind(n)) { Can(DoRead, n, 0); }
    else { Chooses(n); }
    // It may have its promises already, and not know that another chooser was first.
    if (node[n].leader < 0 && Behind(n) && Yes(node[n].promised) >= Majority()) { Can(DoName, n, 0); }
    // A leader "that finds after a restart that it leads the present term, raises it at once
    // and asks nobody."
    if (node[n].again && !Is(WaitsAfterRestart) && !Is(RestartedCounts)) { Can(DoRaise, n, 0); }
    else if (GivesUp(n)) { AsksAndRaises(n); }
  }

  // The nodes that promised node n and can lead, or that cannot. "A node says with its promise
  // if it cannot lead now: its engine is degraded, its last promotion failed".
  fun Choice(n: int, cannot: bool): seq[int] {
    var x: int; var who: seq[int];
    while (x < c.nodes) {
      if (node[n].promised[x] && node[x].failed == cannot) { who += (sizeof(who), x); }
      x = x + 1;
    }
    return who;
  }

  // Whether node n has promises from a majority, but not from one that can lead.
  fun Lacks(n: int): bool {
    var good: int;
    if (node[n].leader >= 0 || node[n].term != term) { return false; }
    good = sizeof(Choice(n, false));
    return good < Majority() && good + sizeof(Choice(n, true)) >= Majority();
  }
  // "If there is no such majority, it asks the members that have not promised, for half of
  // `leader_timeout`, and only then names that node." A node that is up and reached answers in
  // that time.
  fun Half(n: int): int { return (T(n) + 1) / 2; }
  fun Waits(n: int): bool {
    var x: int;
    if (!Lacks(n) || Yes(node[n].promised) == c.nodes || node[n].waits >= Half(n) || Is(NamesItAtOnce)) { return false; }
    while (x < c.nodes) {
      if (node[x].up && Reaches(n, x) && !node[n].promised[x]) { return false; }
      x = x + 1;
    }
    return true;
  }

  // Steps 2 to 4, in a term that has no leader. A request in a term that is over is refused,
  // and changes nothing here.
  fun Chooses(n: int) {
    var x: int; var good: int; var bad: int; var more: bool;
    if (node[n].leader >= 0 || node[n].term != term) { return; }
    // "Whoever raised it goes on with it at once. Any other member does when it has seen it
    // without a leader for `leader_timeout`".
    if (!node[n].raised && !Is(OthersAtOnce)
        && (node[n].seen < T(n) || Is(OthersNever) || Is(RaisesUnnamed))) { return; }
    good = sizeof(Choice(n, false)); bad = sizeof(Choice(n, true));
    if (good >= Majority()) { Can(DoName, n, 0); return; }
    while (x < c.nodes) {
      if (node[x].up && Reaches(n, x) && !node[n].promised[x]) {
        if (good + bad < Majority() || !Is(NamesItAtOnce)) { Can(DoAskPromise, n, x); more = true; }
      }
      x = x + 1;
    }
    // "Of nodes that rank the same, one that can lead is named. If one that cannot lead ranks best
    // alone, the chooser leaves its report out and names the best of a majority without it."
    if (good + bad >= Majority()) {
      if (good > 0) { Can(DoName, n, 0); }
      if (bad > 0 && !more && !Waits(n)) { Can(DoName, n, 1); }
    }
  }

  // "Then it asks the other members of the record's list. It raises the term if a majority,
  // itself included, has heard nothing for `leader_timeout` either, each by its own setting."
  fun AsksAndRaises(n: int) {
    var x: int; var news: bool;
    // "When `leader_timeout` has passed it reads the record."
    if (Behind(n)) { Can(DoRead, n, 0); return; }
    if (Is(RaisesAlone) || (Is(AsksOnlyIfMarked) && !node[n].marked)
        || Yes(node[n].agree) >= Majority() - 1) { Can(DoRaise, n, 0); return; }
    while (x < c.nodes) {
      if (leads >= 0 && leads != x && node[x].up && node[x].silent < T(x)) {
        Reach("a node that does not hear the leader asks one that does");
      }
      if (Asked(n, x) && !node[n].agree[x] && (node[x].term != node[n].term || SaysSilent(x, n))) { news = true; }
      x = x + 1;
    }
    if (news) { Can(DoAskSilent, n, 0); }   // asking again would change nothing
  }

  fun Asked(n: int, x: int): bool { return x != n && node[x].up && Reaches(n, x); }

  // One question to all the others, and their answers. "Only the answers to the last question
  // count."
  fun AskSilent(n: int) {
    var x: int;
    if (!Is(OldAnswersCount)) { node[n].agree = Nobody(); }
    if (c.misses > 0) { node[n].heard = HearsNow(); }
    while (x < c.nodes) {
      if (Asked(n, x)) {
        if (node[x].term > node[n].term) { Read(n); return; }
        if (node[x].term < node[n].term) { Read(x); }
        if (SaysSilent(x, n)) { node[n].agree[x] = true; }
      }
      x = x + 1;
    }
  }

  fun HearsNow(): int {
    var x: int; var hear: int;
    if (leads < 0) { return 0; }
    if (c.misses == 0) { return Reached(leads); }
    while (x < c.nodes) {
      if (node[x].up && (x == leads || (Reaches(x, leads) && node[x].silent < T(x)))) { hear = hear + 1; }
      x = x + 1;
    }
    return hear;
  }

  // "A node that has not been up for as long says that it cannot tell." A leader that does not
  // reach a majority "says that it has heard no leader if it is asked."
  fun SaysSilent(x: int, asker: int): bool {
    if (leads == x) { return Withholds() && !Is(SaysItLeads); }
    if (Is(AskersTimeout)) { return node[x].silent >= T(asker); }
    return node[x].silent >= T(x);
  }

  // =========================================================================
  // The steps.
  // =========================================================================

  fun Take(s: tStep) {
    var n: int; var x: int; var t: tNode;
    n = s.node; x = s.other;
    if (!c.fold) {
      print format("STEP {0} node {1} {2} | record: term {3}, {4} without a marker, leader {5}, marker {6} | leads {7}, asked {8} | {9}",
                   s.what, n, x, term, count, named, marked, leads, asked, node);
    }
    if (s.what == DoTick) { Tick(); return; }
    if (s.what == DoOrder) { Order(); return; }
    if (s.what == DoHeal) {
      links = true; parted = leads >= 0; well = 0; early = false;
      while (n < c.nodes) { node[n].all = false; n = n + 1; }
      return;
    }
    if (s.what == DoPull) { Pull(n); return; }
    if (s.what == DoCrash || s.what == DoBounce) { well = 0; }
    node[n].late = 0;
    if (s.what == DoRead) {
      if (n == leads) { Reach("a leader finds in the record that its term is over"); }
      Read(n);
    }
    // "A node adopts the term first, and only then reads its position and its markers."
    else if (s.what == DoAskPromise) {
      if (node[x].term != term) { Read(x); }
      node[n].promised[x] = true;
    }
    else if (s.what == DoName) { Name(n, x == 1); }
    else if (s.what == DoRegister) { Register(n); }
    else if (s.what == DoAskSilent) { AskSilent(n); }
    else if (s.what == DoMiss) { misses = misses + 1; node[n].silent = T(n); node[n].due = 0; asked[n] = 0; }
    // "It starts again at step 1 of *Becoming the leader*, after a restart too, until the others
    // raise it."
    else if (s.what == DoFail) { node[n].failed = true; if (Is(RaisesIfItFails)) { node[n].busy = -1; Raise(n); } }
    else if (s.what == DoRaise) { Raise(n); }
    else if (s.what == DoCrash) {
      crashes = crashes + 1;
      if (!Works()) { lost = lost + 1; }
      if (leads == n) { NoLeader(); }
      t = Fresh(n); t.up = false; t.term = 0; t.leader = 0; t.count = 0; t.marked = false; t.memory = 0; t.silent = 0;
      node[n] = t;
    }
    else if (s.what == DoBounce) { Starts(n); bounces = bounces + 1; if (!Works()) { bounced = bounced + 1; } }
    else { Starts(n); restarts = restarts + 1; if (!Works()) { back = back + 1; } }
  }

  // A node that was named and has registered nothing starts again. "A leader that has registered
  // its marker does not lead again in that term after a restart".
  fun Starts(n: int) {
    if (leads == n) { NoLeader(); }
    node[n] = Fresh(n);
    if (named < 0) { node[n].promised[n] = true; }
    if (named == n && !marked) { node[n].busy = 0; }
    if (named == n && marked) { node[n].again = true; Reach("a leader comes back after a restart and finds that it leads"); }
  }

  fun NoLeader() {
    var n: int;
    leads = -1; early = false; stale = 0; well = 0; calm = 0; parted = false;
    while (n < c.nodes) { asked[n] = 0; known[n] = true; n = n + 1; }
  }

  // A pull of node n arrives and is answered, or the leader withholds the answer.
  fun Pull(n: int) {
    var silence: bool;
    node[n].due = 0;
    if (Refuses(n)) { node[n].late = 0; node[n].silent = 0; node[n].agree = Nobody(); return; }
    silence = Withholds();
    if (!Is(PartsNoRequests) || !(n in c.copied)) { asked[n] = 0; known[n] = true; }
    if (Withholds()) {
      Reach("a leader does not answer a pull");
      if (!Is(AnswersThoughAlone)) { return; }
    }
    else if (silence) { Reach("a leader that answered nobody answers again"); }
    if (parted) { Reach("a leader works again after a majority did not reach it"); }
    // "An answer to a pull counts, a refusal included, and so does a part of a copy".
    if (Is(OnlySlicesCount) && n in c.copied) { return; }
    if (!node[n].marked) { FindsMarker(n); node[n].marked = true; node[n].count = 0; }
    node[n].late = 0; node[n].silent = 0; node[n].agree = Nobody();
    // Its marker and all before it are on this node now. "It takes no plan until a majority has."
    if (early && !Is(TakesPlansAlone)) { node[n].all = true; }
    if (Is(WaitsSinceHeard)) { node[n].seen = 0; }
  }

  // "Allowed when" "the term has no leader", and only to the record just read.
  fun Name(n: int, cannot: bool) {
    var who: seq[int];
    if (Behind(n)) { Reach("a chooser names too late"); Read(n); return; }
    who = Choice(n, cannot);
    // "Any node may win a tie. So `hand_over` can prefer one, and otherwise a node that chooses
    // names itself: a majority has just answered it."
    if (node[n].all && !node[n].failed && !Is(AnyInATie)) {
      Reach("a chooser that ties with the best names itself");
      who = default(seq[int]); who += (0, n);
    }
    if (c.deny != "" && !node[raiser].up) { Reach("a chooser goes on after the one that raised the term has stopped"); }
    if (cannot) { Reach("a node that cannot lead is named"); }
    if (cannot && node[n].waits > 0) { Reach("a node that cannot lead is named after a wait for the others"); }
    named = who[Which(sizeof(who))]; given = 0;
    Read(n);
  }

  fun Register(n: int) {
    var x: int;
    node[n].busy = -1;
    if (term != node[n].term) { Reach("a leader is ready after the term was raised"); Read(n); return; }
    if (count > 1) { Reach("a leader that needs long registers in a later term"); }
    marked = true; needed = count; count = 0;
    NoLeader();
    leads = n; early = Reached(n) < Majority();
    while (x < c.nodes) {
      node[x].all = x == n && early;
      // "A new leader answers pulls for `leader_timeout` after it has registered, also before a
      // majority has pulled, or its marker would never leave it."
      if (Is(SilentFromStart)) { asked[x] = T(n); }
      known[x] = T(x) == T(n);
      x = x + 1;
    }
    if (Works()) { Worked(); }
    Read(n);
    node[n].silent = 0; node[n].failed = false;
  }

  // "Raise", to the record just read. If it has changed, the swap is refused.
  fun Raise(n: int) {
    if (Behind(n)) { Read(n); return; }
    // P2
    if (leads >= 0) {
      assert !Claims("P2") || HearsNow() < Majority() || (c.misses > 0 && node[n].heard < Majority())
             || (parted && well <= 2 * Gap(0) + c.prompt),
        "P2 a leader that a majority hears is replaced";
      if (c.misses > 0) {   // rightly replaced, and the run ends
        Reach("a leader is replaced that three of five do not hear at the same time");
        calm = c.calm + 1;
        return;
      }
      if (parted && HearsNow() >= Majority()) { Reach("a leader is replaced just after a majority reaches it again"); }
    }
    if (named >= 0 && !marked && !node[named].up) { Reach("a node that stopped before it was ready is given up"); }
    // P4
    if (Claims("P4") && named >= 0 && !marked && node[named].up && !Is(RaisesIfItFails)) {
      assert given >= Doubled(Shorter(), count) - Slack() || Is(FixedWait), format("P4 a node that was named {0} ticks ago is replaced", given);
    }
    Raised();
    if (c.deny != "") { raiser = n; }
    Read(n);
    node[n].raised = true;
  }

  // "An orchestrator that has its own reason to replace a leader need only raise the term."
  fun Order() { orders = orders + 1; Raised(); }

  fun Raised() {
    term = term + 1; count = count + 1; named = -1; marked = false; given = 0; calm = 0;
    if (count == Most()) { Reach("the last term that P1 allows"); }
    // P1
    assert !Claims("P1") || count <= Most(), format("P1 term {0} in a row without a marker", count);
  }

  // Up to how many ticks a wait runs at node n: for the marker of the one that is named, or
  // for a name.
  fun Counts(n: int): int {
    var most: int;
    most = Doubled(T(n), c.most);
    if (Is(WaitsSinceHeard)) { if (leads == n) { return 0; } return most; }
    if (node[n].marked) { return 0; }
    if (node[n].leader >= 0 || Is(WaitsFromTerm) || Is(UnnamedRunsOut)) { return most; }
    return T(n);
  }

  fun Tick() {
    var n: int; var pulling: int;
    while (n < c.nodes) {
      if (node[n].up) {
        if (node[n].seen < Counts(n)) { node[n].seen = node[n].seen + 1; }
        if (leads == n) { node[n].silent = 0; }
        else if (node[n].silent < T(n)) { node[n].silent = node[n].silent + 1; }
        if (node[n].busy >= 0 && (n != c.broken || mended)) { node[n].busy = node[n].busy + 1; }
        if (Pulls(n)) { pulling = pulling + 1; }
        if (Pulls(n) || Refuses(n)) { node[n].due = node[n].due + 1; } else { node[n].due = 0; }
        if (node[n].late < c.prompt) { node[n].late = node[n].late + 1; }
        if (Waits(n)) { node[n].waits = node[n].waits + 1; }
      }
      if (leads >= 0 && n != leads && asked[n] < Counted(n)) { asked[n] = asked[n] + 1; }
      n = n + 1;
    }
    if (Over() && stale < T(leads)) { stale = stale + 1; }
    if (leads < 0 || pulling + 1 < Majority()) { well = 0; }
    else if (well <= 2 * Gap(0) + c.prompt && (parted || well <= Quiet())) { well = well + 1; }
    else { parted = false; }
    if (leads >= 0 && sizeof(c.cut) > 0 && !links && Withholds()) { parted = true; }
    // P6
    assert !Claims("P6") || leads < 0 || well <= Quiet() || !Withholds(),
      "P6 a leader answers nobody, though the pulls of a majority reach it";

    if (leads >= 0 && !Over() && (Works() || !CanGoOn())) { calm = calm + 1; }
    if (UpNow() < Majority()) { out = out + 1; }
    else if (Works()) { Worked(); }
    else if (CanGoOn()) {
      if (named >= 0 && !marked && given < Doubled(Longer(), count)) { given = given + 1; }
      away = away + 1;
      assert !Claims("P3") || away <= Longest(), format("P3 no leader for {0} ticks", away);
    }
  }

  // =========================================================================
  // The properties.
  // =========================================================================

  // P1. The first term whose wait is longer than what the named node takes to learn of it
  // and to be ready gets a marker. Each node that stops may cost one term more, and so may
  // one whose promotion always fails, if a majority without it is up.
  fun Enough(): int {
    var k: int;
    k = 1;
    while (k < c.most && Doubled(Shorter(), k) <= Slack() + c.prompt + c.slow) { k = k + 1; }
    return k;
  }
  // To ask for the promises, to name the best, and for that one to learn it. Half() may come on
  // top for a node that cannot lead, but the other terms leave room for that in every row.
  fun Naming(): int { return (Majority() + 1) * c.prompt; }
  // Counted from when the chooser saw the term, naming is a part of the wait.
  fun Slack(): int { if (Is(WaitsFromTerm)) { return Naming(); } return 0; }
  fun Most(): int {
    if (c.broken >= 0) { return Enough() + lost + 1; }
    return Enough() + lost;
  }

  // P3. A leader may stop as soon as it has registered. A node that waits for it then reads
  // the record when its wait is over, finds the marker, and counts leader_timeout from
  // there. Then the waits of all terms but the last, with what it takes to ask
  // and to raise after each. Then the last one. A node that starts again has heard a
  // leader for leader_timeout, for all it knows. If the one that raised the term stops, the
  // others wait leader_timeout before they go on.
  // A leader whose term an orchestrator raised has leader_timeout to find out, and nobody goes on
  // for another. One that most
  // nodes cannot reach falls silent after leader_timeout, and the nodes that hear it give it up
  // after another. Each such node may be named once more.
  fun Longest(): int {
    var t: int; var n: int; var bad: int;
    t = Doubled(Longer(), needed) + Longer() + (Majority() + 1) * c.prompt + Rounds();
    if (orders > 0) { t = t + 2 * Longer(); }
    if (sizeof(c.cut) > 0 && c.nodes > 3) {
      while (n < c.nodes) { if (Reached(n) < Majority()) { bad = bad + 1; } n = n + 1; }
      t = t + Longer() + bad * (2 * Longer() + (Majority() + 1) * c.prompt + Rounds());
    }
    return t + (lost + back + bounced) * Longer();
  }
  fun Rounds(): int {
    var k: int; var t: int;
    k = 1;
    while (k < Most()) { t = t + Naming() + Doubled(Longer(), k) + (Majority() + 1) * c.prompt; k = k + 1; }
    return t + Naming() + c.slow;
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
  // one.
  fun Fold() {
    var i: int; var n: int;
    while (i < c.nodes - 1) {
      n = 0;
      while (n < c.nodes - 1 - i) {
        if (Alike(n, n + 1) && Key(n) < Key(n + 1)) { Swap(n, n + 1); }
        n = n + 1;
      }
      i = i + 1;
    }
  }

  // Whether nodes n and m have the same setting, and the same links to all others.
  fun Alike(n: int, m: int): bool {
    var x: int;
    if (n == c.broken || m == c.broken || T(n) != T(m) || (n in c.copied) != (m in c.copied)) { return false; }
    if (c.firm && (n == 0 || m == 0)) { return false; }
    while (x < c.nodes) {
      if (x != n && x != m && Reaches(n, x) != Reaches(m, x)) { return false; }
      x = x + 1;
    }
    return true;
  }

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
    k = k * 7 + asked[n];
    k = k * 5 + x.waits;
    k = k * 5 + term - x.term;
    if (x.marked) { k = k + 1000003; }
    if (x.leader < 0) { k = k + 2000003; }
    if (named == n) { k = k + 4000037; }
    if (leads == n) { k = k + 8000009; }
    if (x.again) { k = k + 16000057; }
    if (x.failed) { k = k + 64000031; }
    if (x.all) { k = k + 32000011; }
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
    n = asked[a]; asked[a] = asked[b]; asked[b] = n; n = 0;
    y = known[a]; known[a] = known[b]; known[b] = y;
    named = Other(named, a, b); leads = Other(leads, a, b); raiser = Other(raiser, a, b);
    while (n < c.nodes) {
      node[n].leader = Other(node[n].leader, a, b);
      y = node[n].promised[a]; node[n].promised[a] = node[n].promised[b]; node[n].promised[b] = y;
      y = node[n].agree[a]; node[n].agree[a] = node[n].agree[b]; node[n].agree[b] = y;
      n = n + 1;
    }
  }
}

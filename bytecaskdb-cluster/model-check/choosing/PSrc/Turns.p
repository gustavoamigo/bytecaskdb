// SPDX-License-Identifier: MIT
// Step 4 of *Choosing a leader* and *When a term gets no marker*, without anything else: does a healthy
// node come to lead while a minority is broken for good?
//
// One step is one term. Trying.p has what happens inside of a term, and follows a few of them from one
// start. Here a run begins with logs of `ranks` different ranks and any set of nodes that say that they
// cannot lead, and goes through as many terms as it takes.
//
// A broken node is of one of three kinds:
// - it registers and then its engine fails, so the next term is raised at once or some time later;
// - its promotion fails;
// - its promotion never ends, and it ingests nothing from then on.
// It promises in any term or not. The healthy ones always do in the end, and need `slow` to be
// ready, in units in which leader_timeout is 2. Whoever is named has the wait of the term and no more.
// One that is ready too late steps down, which is no failure. Before a broken leader fails, others may
// have ingested its marker: `reach` says who.
//
// N1 if nobody that may be named can lead, the best of the healthy nodes is named once in any terms
//    that follow each other, as many as there are members
// N2 a healthy node registers in time within `limit` terms

enum tTurnRule {
  TurnAsWritten,
  TurnByPlace,     // the turn goes by the place among the nodes that may be named, not among the members
  TurnNever,       // the best that cannot lead is named each time
  WaitSinceMarker, // the wait doubles for each term since the last marker
  // A rule that the text does not have.
  TurnMarkersOnly  // a node goes on saying that it cannot lead when it has ingested nothing but markers
}

enum tReach { ReachesNobody, ReachesAllOrNobody, ReachesAny }
enum tKind { Works, Registers, Fails, NeverEnds }

type tTurnSetup = (
  rule: tTurnRule,
  deny: string,      // a situation the run must not reach, to show that it does
  only: string,      // "" or the one property that is checked
  nodes: int,
  kinds: seq[tKind], // of each member. Empty: any, with a majority that works
  ranks: int,        // how many different ranks the logs may have at first
  slow: int,
  limit: int,
  reach: tReach      // who ingests the marker of a leader that fails: of all the others that can, any or some
);

type tMember = (kind: tKind, can: bool, rank: int, left: int); // left: what an earlier promotion still needs, -1 if it never ends

machine Turning {
  var c: tTurnSetup;
  var term: int;
  var member: seq[tMember];
  var recent: seq[bool]; // which of the last twelve terms have no marker, the last one first
  var since: int;        // terms since the last marker
  var terms: int;
  var passed: int;       // terms in a row that had to name a node that cannot lead, and not the best healthy one
  var top: int;

  start state Begins {
    entry (setup: tTurnSetup) {
      var n: int; var bad: int; var m: tMember;
      c = setup;
      term = choose(Period());
      while (n < c.nodes) {
        m = default(tMember);
        if (sizeof(c.kinds) > 0) { m.kind = c.kinds[n]; }
        else if (bad < c.nodes - Majority() && $) {
          bad = bad + 1;
          if ($) { m.kind = Registers; } else if ($) { m.kind = Fails; } else { m.kind = NeverEnds; }
        }
        m.can = $;
        m.rank = 1 + Pick(c.ranks);
        if (m.rank > top) { top = m.rank; }
        member += (n, m);
        n = n + 1;
      }
      Lowers();
      goto Goes;
    }
  }

  state Goes {
    entry { send this, eStep; }
    on eStep do { if (!Term()) { send this, eStep; } }
  }

  fun Is(r: tTurnRule): bool { return c.rule == r; }
  fun Claims(p: string): bool { return c.only == "" || c.only == p; }
  fun Reach(what: string) { assert c.deny != what, what; }
  fun Mod(a: int, b: int): int { return a - a / b * b; }
  // Only its remainder counts, by the number of members or of those that may be named.
  fun Period(): int { if (!Is(TurnByPlace)) { return c.nodes; } if (c.nodes == 3) { return 6; } return 60; }
  fun Majority(): int { return c.nodes / 2 + 1; }

  // "Name one that ranks at least as high as a majority": "of those that promised, itself counted, so
  // many must not rank higher that they are a majority of the members."
  fun High(promised: set[int]): seq[int] {
    var x: int; var y: int; var below: int; var who: seq[int];
    while (x < c.nodes) {
      below = 0;
      foreach (y in promised) { if (member[y].rank <= member[x].rank) { below = below + 1; } }
      if (x in promised && below >= Majority()) { who += (sizeof(who), x); }
      x = x + 1;
    }
    return who;
  }
  fun BestOf(who: seq[int]): seq[int] {
    var x: int; var most: int; var best: seq[int];
    foreach (x in who) { if (member[x].rank > most) { most = member[x].rank; } }
    foreach (x in who) { if (member[x].rank == most) { best += (sizeof(best), x); } }
    return best;
  }
  fun Can(n: int): bool { return member[n].can && member[n].left == 0; }
  fun Those(who: seq[int]): seq[int] {
    var x: int; var can: seq[int];
    foreach (x in who) { if (Can(x)) { can += (sizeof(can), x); } }
    return can;
  }
  // "If there is still none, name one that cannot, each in turn: the number of the term says whose turn
  // it is." The members take turns, and the turn of one that may not be named goes to the next one.
  fun Turn(who: seq[int]): seq[int] {
    var i: int; var one: seq[int];
    if (Is(TurnNever)) { return BestOf(who); }
    if (Is(TurnByPlace)) { one += (0, who[Mod(term, sizeof(who))]); return one; }
    while (!(Mod(term + i, c.nodes) in who)) { i = i + 1; }
    one += (0, Mod(term + i, c.nodes));
    return one;
  }

  // Everyone that this term may name.
  fun Named(): seq[int] {
    var x: int; var y: int; var bad: seq[int]; var good: set[int]; var all: set[int]; var i: int; var k: int; var who: seq[int]; var more: seq[int];
    // "Wait for promises from a majority", any one, and "take the best that can lead". Node x is that in a
    // majority of nodes that rank no higher. "Logs that rank the same are equally good, and any of them may
    // be named."
    while (x < c.nodes) {
      if (member[x].kind == Works) { good += (x); } else { bad += (sizeof(bad), x); }
      y = 0; k = 0;
      while (y < c.nodes) {
        if (member[y].rank <= member[x].rank) { k = k + 1; }
        y = y + 1;
      }
      if (Can(x) && k >= Majority()) { who += (sizeof(who), x); }
      x = x + 1;
    }
    // "If none can, ask the members that have not promised": all the healthy ones do then, and any of the
    // others.
    i = 0; k = 1;
    foreach (x in bad) { k = k * 2; }
    while (i < k) {
      all = good; y = i;
      foreach (x in bad) { if (Mod(y, 2) == 1) { all += (x); } y = y / 2; }
      if (sizeof(Those(High(all))) == 0) {
        more = Turn(High(all));
        foreach (x in more) { if (!(x in who)) { who += (sizeof(who), x); } }
      }
      i = i + 1;
    }
    return who;
  }

  // "twice as long for each of the twelve terms before it that has no marker, up to 64 times."
  fun Wait(): int {
    var i: int; var k: int; var w: int;
    if (Is(WaitSinceMarker)) { k = since; }
    else { while (i < sizeof(recent)) { if (recent[i]) { k = k + 1; } i = i + 1; } }
    w = 2; i = 0;
    while (i < k && i < 6) { w = w * 2; i = i + 1; }
    return w;
  }
  fun Ends(marker: bool) {
    recent += (0, !marker);
    if (sizeof(recent) > 12) { recent -= (12); }
    if (!Is(WaitSinceMarker) || marker) { since = 0; } else { since = since + 1; }
  }
  fun Passes(time: int) {
    var n: int;
    while (n < c.nodes) {
      if (member[n].left > time) { member[n].left = member[n].left - time; } else if (member[n].left > 0) { member[n].left = 0; }
      n = n + 1;
    }
  }

  // Others ingest the marker of leader x, and rank as high then. "one of these is true and it has ingested
  // nothing and completed no copy since": that has ended for them.
  fun Ingest(x: int) {
    var n: int; var all: bool; var some: bool;
    if (c.reach == ReachesNobody) { return; }
    if (c.reach == ReachesAllOrNobody) { all = $; if (!all) { return; } }
    while (n < c.nodes) {
      if (n != x && member[n].left == 0) {
        some = all;
        if (!all) { some = $; }
        if (some) {
          member[n].rank = top;
          if (!member[n].can && !Is(TurnMarkersOnly)) {
            member[n].can = true;
            if (member[n].kind != Works) { Reach("a broken node says that it can lead again"); }
          }
        }
      }
      n = n + 1;
    }
  }

  // One term. Whether a healthy node leads after it.
  fun Term(): bool {
    var n: int; var who: seq[int]; var x: int; var w: int; var best: int; var open: bool;
    term = Mod(term + 1, Period()); terms = terms + 1;
    who = Named();
    x = who[Pick(sizeof(who))];
    while (n < c.nodes) {
      if (member[n].kind == Works && member[n].rank > best) { best = member[n].rank; }
      open = open || member[n].left > 0;
      n = n + 1;
    }
    w = Wait();
    print format("STEP term {0} names {1} of {2} with {3} | {4}", term, x, who, w, member);
    if (Can(x)) { passed = 0; }
    else {
      Reach("nobody that may be named can lead");
      if (member[x].kind == Works && member[x].rank == best) { passed = 0; } else { passed = passed + 1; }
      assert !Claims("N1") || passed < c.nodes, "N1 a healthy node is not named for as many terms as there are members";
    }
    if (member[x].kind == Works) {
      if (member[x].left + c.slow <= w) { Reach("a healthy node leads"); return true; }
      // It begins again when the earlier promotion has ended.
      if (member[x].left <= w) { member[x].left = member[x].left + c.slow; }
    } else { member[x].can = false; }
    if (member[x].kind == NeverEnds) { member[x].left = -1; }
    if (member[x].kind == Registers) {
      Reach("a broken node registers");
      top = top + 1; member[x].rank = top;
      Ingest(x);
      Ends(true);
      if (open && $) { Passes(2); }
    } else { Ends(false); Passes(w); }
    Lowers();
    assert !Claims("N2") || terms < c.limit, "N2 no healthy node leads after that many terms";
    return false;
  }

  // Only the order of the ranks counts. They are as small as they can be, so that states are the same that
  // differ in nothing else.
  fun Lowers() {
    var n: int; var r: int; var gone: bool;
    r = 1;
    while (r <= top) {
      gone = true; n = 0;
      while (n < c.nodes) { if (member[n].rank == r) { gone = false; } n = n + 1; }
      if (gone) {
        n = 0;
        while (n < c.nodes) { if (member[n].rank > r) { member[n].rank = member[n].rank - 1; } n = n + 1; }
        top = top - 1;
      } else { r = r + 1; }
    }
  }
  fun Pick(n: int): int { if (n == 1) { return 0; } return choose(n); }
}

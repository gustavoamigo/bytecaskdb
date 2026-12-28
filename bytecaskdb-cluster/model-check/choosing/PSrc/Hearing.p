// SPDX-License-Identifier: MIT
// *Giving up on a leader*, its first list: how long a node may be without an answer from a
// leader that is well, how soon it notices one whose disk hangs, and how long that leader may
// be without a request of the node.
//
// One leader, and the pull loop of one node. Time is a step, the tick. The order and the
// length of everything are free within what the row sets: a message is on its way for up to
// `delay` ticks, `ingest()` takes up to `ingest`, a write of the leader up to `write`.
// These three are assumptions about the network and the disks. A run ends after `ticks`.
//
// H1 a node that reaches a leader that is well never finds it silent for leader_timeout,
//    not even just after the leader has registered its marker
// H2 a leader whose write does not return is found silent by this node, at the latest when
//    that write is a quarter of the leader's leader_timeout, one of the node's and one message
//    old
// H3 a leader never counts a node as gone that reaches it: it "reaches a majority if so many
//    members, itself counted, have pulled, or had a pull waiting, within the last
//    `leader_timeout`: for each the setting that its pull carries."
//
// A node that is being copied is refused until its copy is complete. The parts are not modelled: "A
// part of a copy does not count".

enum tPullRule {
  PullAsWritten,
  AnswersThroughHang,  // it answers a waiting pull with nothing in it while its write hangs
  EntriesThroughHang,  // while its write hangs it still answers a pull when it has entries for it
  AnswersWhenThereIs,  // it answers a waiting pull only when there is something
  AnswersAtTimeout,    // it answers a waiting pull after leader_timeout, not a quarter of it
  AnswersByItsOwn,     // it answers after a quarter of its own leader_timeout, if longer too
  CountsByTheLeaders,  // it counts a node as gone after its own leader_timeout, not the node's
  RefusedNotCounted,   // what it refused before it had registered does not tell it the node's
  SlicesOnly,          // a refusal does not count as hearing the leader
  CopiedDoesNotPull    // a node that is being copied does not go on pulling
}

type tPulls = (
  rule: tPullRule,
  deny: string,   // a situation the run must not reach, to show that it does
  only: string,   // "" or the one property that is checked
  timeout: int,   // leader_timeout of the node
  own: int,       // of the leader
  delay: int,
  ingest: int,
  write: int,     // the longest that a write of the leader takes, 0 for no writes
  hangs: bool,    // one write never returns
  again: int,     // ticks until a node that was refused pulls again
  call: int,      // ticks until a node gives up a pull that has no answer
  losses: int,    // messages that may be lost between two answers
  ready: bool,    // the leader has registered. If not, it may do so at any time
  behind: int,    // slices that the node needs to reach the end of the leader's log
  copied: bool,   // it needs a copy, which is complete at any time
  ticks: int
);

enum tAt { ToLeader, Waits, ToNode, Refusal, Ingests, Pauses, Nowhere }
enum tHow { HTick, HArrives, HAnswers, HRefuses, HHeard, HRefused, HIngested, HPullsAgain, HGivesUpCall, HLost, HCopied, HWrites, HWritten, HRegisters }

machine Hearing {
  var c: tPulls;
  var clock: int;
  // The node's pull: where it is, for how many ticks it has been there, and for how many
  // the call has run.
  var at: tAt;
  var since: int;
  var call: int;
  var silent: int;     // ticks since the node has heard the leader, or since it can
  var lost: int;       // messages lost since then
  var behind: int;
  var copied: bool;    // it is being copied
  var known: bool;     // the leader has had a pull, so it knows the node's leader_timeout
  var refused: bool;   // the refusal is of a leader that has registered
  var asked: int;      // ticks since a request of the node has arrived or was waiting, or since it can
  // The leader.
  var ready: bool;
  var writes: bool;
  var written: int;    // ticks that its write has been in the engine
  var hung: bool;
  var over: bool;
  var todo: seq[tHow];

  start state Running {
    entry (setup: tPulls) {
      c = setup;
      ready = c.ready; known = c.ready; behind = c.behind; copied = c.copied; at = ToLeader;
      send this, eStep;
    }
    on eStep do {
      if (over || clock >= c.ticks) { return; }
      Possible();
      Take(todo[Pick(sizeof(todo))]);
      todo = default(seq[tHow]);
      send this, eStep;
    }
  }

  fun Is(r: tPullRule): bool { return c.rule == r; }
  fun Claims(p: string): bool { return c.only == "" || c.only == p; }
  fun Reach(what: string) { assert c.deny != what, what; }
  fun Can(s: tHow) { todo += (sizeof(todo), s); }

  // "The leader answers a waiting pull after a quarter of `leader_timeout` at the latest, with
  // nothing in it if there is nothing. The pull carries the setting of its node, and the shorter
  // one of the two is used."
  fun Longest(): int {
    if (Is(AnswersAtTimeout)) { return c.timeout; }
    if (Is(AnswersByItsOwn) || c.own < c.timeout) { return c.own / 4; }
    return c.timeout / 4;
  }

  // For how long the leader counts the node. "A new leader answers pulls for `leader_timeout`
  // after it has registered, also before a majority has pulled": by its own setting, for a node
  // that has not pulled yet.
  fun Counted(): int {
    if (Is(CountsByTheLeaders) || !known) { return c.own; }
    return c.timeout;
  }

  // "In two cases it answers no pull: while a write of its own has been in the engine for longer than a
  // quarter of `leader_timeout`".
  fun Withholds(): bool {
    if (!writes || written <= c.own / 4 || Is(AnswersThroughHang)) { return false; }
    return !(Is(EntriesThroughHang) && behind > 0);
  }

  fun Possible() {
    var tick: bool;
    tick = true;
    if (at == ToLeader) {
      Can(HArrives);
      if (since >= c.delay) { tick = false; }
    } else if (at == Waits) {
      if (!ready || (copied && !Withholds())) { Can(HRefuses); tick = false; }
      else if (!Withholds()) {
        if (!Is(AnswersWhenThereIs) || behind > 0) { Can(HAnswers); }
        // What is there is sent at once, and a pull that was held back too.
        if (behind > 0 || (since >= Longest() && !Is(AnswersWhenThereIs))) { tick = false; }
      }
    } else if (at == ToNode) {
      Can(HHeard);
      if (since >= c.delay) { tick = false; }
    } else if (at == Refusal) {
      Can(HRefused);
      if (since >= c.delay) { tick = false; }
    } else if (at == Ingests) {
      // A pull and what follows take a tick at least.
      if (call + since > 0) {
        Can(HIngested);
        if (since >= c.ingest) { tick = false; }
      }
    } else if (at == Pauses) {
      if (since >= c.again) { Can(HPullsAgain); tick = false; }
    }
    if ((at == ToLeader || at == ToNode || at == Refusal) && lost < c.losses) { Can(HLost); }
    if (at != Ingests && at != Pauses && call >= c.call && !(Is(CopiedDoesNotPull) && copied)) { Can(HGivesUpCall); tick = false; }
    if (ready) {
      if (!writes && (c.write > 0 || c.hangs)) { Can(HWrites); }
      if (writes && !hung) {
        if (written > 0) {
          Can(HWritten);
          if (written >= c.write) { tick = false; }
        }
      }
    } else { Can(HRegisters); }
    if (copied && ready) { Can(HCopied); }
    if (tick) { Can(HTick); }
  }

  fun Go(where: tAt) { at = where; since = 0; }

  fun Take(s: tHow) {
    print format("STEP {0} tick {1} | pull {2} for {3}, call {4} | silent {5}, asked {10} | leader ready {6}, writes {7} for {8}, hung {9}",
                 s, clock, at, since, call, silent, ready, writes, written, hung, asked);
    if (s == HTick) { Tick(); }
    else if (s == HArrives) { Go(Waits); asked = 0; known = true; }
    else if (s == HAnswers) { Go(ToNode); }
    else if (s == HRefuses) { refused = ready; Go(Refusal); }
    // "An answer to a pull counts, a refusal included, if the leader of the node's term gave it while
    // it led: registered, and not stepped down."
    else if (s == HHeard) {
      silent = 0; lost = 0;
      if (behind > 0) { behind = behind - 1; }
      Go(Ingests);   // an empty one takes less
    }
    else if (s == HRefused) {
      if (refused) {
        if (!Is(SlicesOnly)) { silent = 0; }
        lost = 0;
        Reach("a node is told that it has to be copied");
        if (Is(CopiedDoesNotPull) && copied) { Go(Nowhere); return; }
      }
      // "and pulls again a quarter of it after a refusal."
      Go(Pauses);
    }
    // After a swap it knows no committed position, so what it asks next is answered at once: "A waiting
    // pull is answered as soon as the leader has a higher one of either".
    else if (s == HCopied) { copied = false; behind = behind + 1; if (Is(CopiedDoesNotPull)) { Pull(); } }
    else if (s == HIngested || s == HPullsAgain) { Pull(); }
    else if (s == HGivesUpCall) { Reach("a call without an answer is given up"); Pull(); }
    else if (s == HLost) { lost = lost + 1; Go(Nowhere); }
    else if (s == HWrites) { writes = true; written = 0; if (c.hangs && (c.write == 0 || $)) { hung = true; } }
    else if (s == HWritten) {
      if (Withholds()) { Reach("a slow write ends in time"); }
      writes = false; written = 0;
      // Its entry is there for the pull that waits.
      if (at == Waits) { Go(ToNode); }
    }
    else { ready = true; silent = 0; asked = 0; if (Is(RefusedNotCounted)) { known = false; } }
  }

  fun Pull() { Go(ToLeader); call = 0; }

  fun Tick() {
    clock = clock + 1;
    since = since + 1;
    if (at != Ingests && at != Pauses) { call = call + 1; }
    if (writes) { written = written + 1; }
    if (ready) { silent = silent + 1; asked = asked + 1; }
    if (silent >= c.timeout) {
      assert !Claims("H1") || hung, "H1 a leader that is well is found silent";
      Reach("a leader whose disk hangs is found silent");
      over = true;
      return;
    }
    if (at == Waits) { asked = 0; }
    assert !Claims("H3") || asked < Counted(), "H3 a leader counts a node as gone that reaches it";
    if (hung) { assert !Claims("H2") || written < c.timeout + c.own / 4 + c.delay, "H2 a leader whose disk hangs is still heard"; }
  }

  // The checker allows 250 options for one place in the source along a schedule.
  fun Pick(n: int): int {
    if (n == 1) { return 0; }
    if (clock < 24) {
      if (clock < 6) { return choose(n); }
      if (clock < 12) { return choose(n); }
      if (clock < 18) { return choose(n); }
      return choose(n);
    }
    if (clock < 30) { return choose(n); }
    if (clock < 36) { return choose(n); }
    if (clock < 42) { return choose(n); }
    return choose(n);
  }
}

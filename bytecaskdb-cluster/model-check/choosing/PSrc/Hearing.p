// SPDX-License-Identifier: MIT
// *Giving up on a leader*, its first point: how long a node may be without an answer from
// a leader that is well, and how soon it notices one whose disk hangs.
//
// One leader, and the pull loop of one node. Time is a step, the tick. The order and the
// length of everything are free within what the row sets: a message is on its way for up to
// `delay` ticks, `ingest()` takes up to `ingest`, a write of the leader up to `write`.
// These three are assumptions about the network and the disks. A run ends after `ticks`.
//
// H1 a node that reaches a leader that is well never finds it silent for leader_timeout,
//    not even just after the leader has registered its marker
// H2 a leader whose write does not return is found silent by this node, at the latest when
//    that write is leader_timeout, a quarter of it and one message old
//
// T6 and T7, which the text does not say clearly, are in checks.txt.

enum tPullRule {
  PullAsWritten,
  AnswersThroughHang,  // it answers a waiting pull with nothing in it while its write hangs
  EntriesThroughHang,  // while its write hangs it still answers a pull when it has entries for it
  AnswersWhenThereIs,  // it answers a waiting pull only when there is something
  AnswersAtTimeout     // it answers a waiting pull after leader_timeout, not a quarter of it
}

type tPulls = (
  rule: tPullRule,
  deny: string,   // a situation the run must not reach, to show that it does
  timeout: int,   // leader_timeout
  delay: int,
  ingest: int,
  write: int,     // the longest that a write of the leader takes, 0 for no writes
  hangs: bool,    // one write never returns
  again: int,     // ticks until a node that was refused pulls again
  call: int,      // ticks until a node gives up a pull that has no answer
  losses: int,    // messages that may be lost between two answers
  ready: bool,    // the leader has registered. If not, it may do so at any time
  behind: int,    // slices that the node needs to reach the end of the leader's log
  ticks: int
);

enum tAt { ToLeader, Waits, ToNode, Refusal, Ingests, Pauses, Nowhere }
enum tHow { HTick, HArrives, HAnswers, HRefuses, HHeard, HRefused, HIngested, HPullsAgain, HGivesUpCall, HLost, HWrites, HWritten, HRegisters }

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
      ready = c.ready; behind = c.behind; at = ToLeader;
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
  fun Reach(what: string) { assert c.deny != what, what; }
  fun Can(s: tHow) { todo += (sizeof(todo), s); }

  // "It answers a waiting pull after a quarter of `leader_timeout` at the latest, with
  // nothing in it if there is nothing."
  fun Longest(): int {
    if (Is(AnswersAtTimeout)) { return c.timeout; }
    return c.timeout / 4;
  }

  // T6. "It does not while a write of its own has been in the engine for longer than that: a
  // leader whose disk hangs must be given up too."
  fun Withholds(): bool {
    if (!writes || written <= c.timeout / 4 || Is(AnswersThroughHang)) { return false; }
    return !(Is(EntriesThroughHang) && behind > 0);
  }

  fun Possible() {
    var tick: bool;
    tick = true;
    if (at == ToLeader) {
      Can(HArrives);
      if (since >= c.delay) { tick = false; }
    } else if (at == Waits) {
      if (!ready) { Can(HRefuses); tick = false; }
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
    if (at != Ingests && at != Pauses && call >= c.call) { Can(HGivesUpCall); tick = false; }
    if (ready) {
      if (!writes && (c.write > 0 || c.hangs)) { Can(HWrites); }
      if (writes && !hung) {
        if (written > 0) {
          Can(HWritten);
          if (written >= c.write) { tick = false; }
        }
      }
    } else { Can(HRegisters); }
    if (tick) { Can(HTick); }
  }

  fun Go(where: tAt) { at = where; since = 0; }

  fun Take(s: tHow) {
    print format("STEP {0} tick {1} | pull {2} for {3}, call {4} | silent {5} | leader ready {6}, writes {7} for {8}, hung {9}",
                 s, clock, at, since, call, silent, ready, writes, written, hung);
    if (s == HTick) { Tick(); }
    else if (s == HArrives) { Go(Waits); }
    else if (s == HAnswers) { Go(ToNode); }
    else if (s == HRefuses) { Go(Refusal); }
    // "A leader is heard in every answer to a pull."
    else if (s == HHeard) {
      silent = 0; lost = 0;
      if (behind > 0) { behind = behind - 1; }
      Go(Ingests);   // an empty one takes less
    }
    else if (s == HRefused) { Go(Pauses); }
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
    else { ready = true; silent = 0; }
  }

  fun Pull() { Go(ToLeader); call = 0; }

  fun Tick() {
    clock = clock + 1;
    since = since + 1;
    if (at != Ingests && at != Pauses) { call = call + 1; }
    if (writes) { written = written + 1; }
    if (ready) { silent = silent + 1; }
    if (silent >= c.timeout) {
      assert hung, "H1 a leader that is well is found silent";
      Reach("a leader whose disk hangs is found silent");
      over = true;
      return;
    }
    if (hung) { assert written < c.timeout + c.timeout / 4 + c.delay, "H2 a leader whose disk hangs is still heard"; }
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

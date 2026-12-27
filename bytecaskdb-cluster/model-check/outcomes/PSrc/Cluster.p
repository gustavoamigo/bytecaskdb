// SPDX-License-Identifier: MIT
// The leader, the nodes, their threads and the network as one state. Each step
// is one action the design treats as atomic, and the next is any that is
// enabled, so every interleaving of the steps is a run of the model.
//
// The log is a list of plans: plan p writes a key of its own. A position is the
// number of writes in the log up to there. What a node reads is the prefix of
// the leader's log it has ingested. The state is one map per field, which the
// exhaustive checker runs several times faster than maps of records.
//
// There is one history: a leader keeps its log over a restart, and one that is
// replaced had all of it copied. So a node never holds what its leader never
// had, and the rule that tells it so ("send this node's position with the
// question") is checked in ../following, with the replacement of a leader. A wait()
// that answers OtherHistory is not here either: ../following has the operator's, ../sql
// the one for a position that a commit or a catch_up() left.
//
// A catch_up() that has its position and runs out of time returns it, and wait()
// for it "completes the call". That is a call that has its position and goes on
// waiting: whatever may happen in between may happen while it waits. The one
// thing that would end the call and not the position is a restart of the node, so
// a call that has its position outlives one here. It counts for the commits that
// had returned Unknown when it was called, not for those of the process that
// ended (tcEarlierPositionCounts).
//
// Assumed, each with a row that shows what breaks without it:
// - an id belongs to one running process (tcOneId...);
// - the transport delivers a request at most once (...TransportDeliversTwice);
// - apply_batch reports a conflict only with a published write
//   (tcConflictWithUnpublished).
// Left out: a plan that writes nothing, and what a second process under one id
// does to the leader's pulls and its vacuum.
machine Cluster {
  var cfg: tConfig;

  // Faults the environment may still inject.
  var losses: int;
  var nodeCrashes: int;
  var leaderCrashes: int;
  var failures: int;
  var replacements: int;

  // The leader. file[0 .. visible) is durable and published. What follows was
  // appended and not yet synced, or was left there by a failed apply_batch.
  var file: seq[int];
  var visible: int;
  var degraded: bool;
  var leads: bool;                     // it is still the leader

  // By plan. A plan is sent once, so its number is its request's too.
  var home: map[int, int];             // the node it is committed on
  var sessionOf: map[int, int];
  var thread: map[int, tThread];
  var outcome: map[int, tOutcome];     // what commit() returns
  var at: map[int, int];               // and its position
  var call: map[int, tCall];
  var answer: map[int, tAnswer];
  var latePlan: map[int, bool];        // given up by its caller, still in the network
  var lateSettle: map[int, bool];
  var unsettled: map[int, bool];       // on the node's list of Unknown commits
  var done: map[int, bool];            // the node has the outcome
  var carries: map[int, int];          // the lowest number its plan carries, while it is in the network
  var cut: map[int, bool];             // its process ended inside commit()
  var memory: map[int, tRequest];      // the leader's
  var result: map[int, tOutcome];      // the leader's, once memory is Ended
  var resultAt: map[int, int];
  var letGo: map[int, bool];           // the leader dropped the outcome, not the number
  var lostTo: map[int, int];           // Conflict: the plan whose write refused it
  var early: map[int, int];            // ConflictPositionFirst only: the position before the check
  var tookDegraded: map[int, bool];    // DegradedTakesPlan only: apply_batch was called on a degraded leader
  var threw: map[int, bool];           // apply_batch threw under it, on a leader healthy when it was called
  var verdict: map[int, tVerdict];     // what the node showed after a catch_up()

  // By session: 1, 2, ... as the ids are drawn.
  var sessionNode: map[int, int];
  var sessionProcess: map[int, int];
  var openCall: map[int, tCall];
  var lateOpen: map[int, bool];
  var sessionMemory: map[int, tMemory];  // the leader's
  var sessionLost: map[int, bool];       // a leader that knew it has died
  var lowest: map[int, int];             // the highest lowest number the leader has received
  var openWaits: map[int, set[int]];     // running requests its OPEN waits for
  var replaces: map[int, int];           // the session its OPEN names, 0 for none
  var refusedFor: map[int, int];         // refused: the session that is open, or -1 for "not the leader"

  // By node.
  var process: map[int, int];
  var session: map[int, int];          // the one its threads share, 0 for none
  var opening: map[int, int];          // the one it waits for the leader to open. TwoOpensAtOnce has a second, at node + 10
  var known: map[int, int];            // the last it knows to be open
  var holds: map[int, int];            // its durable_sequence()

  // By catch_up().
  var catchUpNode: map[int, int];
  var step: map[int, tCatchUpStep];
  var askCall: map[int, tCall];
  var settling: map[int, int];         // the request it is settling
  var askSession: map[int, int];
  var askAt: map[int, int];
  var askRefused: map[int, bool];      // the answer: this session is not open
  var askHealthy: map[int, bool];      // the answer: the leader is not degraded
  var asked: map[int, bool];           // AskBeforeSettle only
  var settled: map[int, set[int]];     // CatchUpSettlesAll only
  var before: map[int, set[int]];      // commits that had returned Unknown when it began
  var acked: map[int, set[int]];       // commits acknowledged anywhere when it began

  start state Run {
    entry (c: tConfig) {
      var i: int;
      var n: int;
      cfg = c;
      losses = c.losses;
      nodeCrashes = c.nodeCrashes;
      leaderCrashes = c.leaderCrashes;
      failures = c.failures;
      replacements = c.replacements;
      leads = true;
      AddNode(0);
      sessionLost[0] = false;  // a commit on the leader has no session
      foreach (n in cfg.plans) {
        i = i + 1;
        AddNode(n);
        AddPlan(i, n);
      }
      i = 0;
      foreach (n in cfg.catchUps) {
        i = i + 1;
        AddNode(n);
        AddCatchUp(i, n);
      }
      send this, eStep;
    }
    on eStep do {
      var acts: seq[tAct];
      acts = Commits(acts);
      acts = LeaderSteps(acts);
      acts = NodeSteps(acts);
      acts = CatchUps(acts);
      if (sizeof(acts) == 0) { CheckNothingStuck(); }
      acts = Late(acts);
      if (losses > 0) { acts = Losses(acts); }
      acts = Failures(acts);
      if (sizeof(acts) > 0) {
        Take(acts[Pick(sizeof(acts))]);
        CheckOutcomes();
        send this, eStep;
      }
    }
  }

  // PEx allows 20 options for one choose, and 250 for one place in the source
  // along a schedule.
  fun Pick(n: int): int {
    if (n == 1) { return 0; }
    if (n == 2) { return choose(2); }
    if (n == 3) { return choose(3); }
    if (n == 4) { return choose(4); }
    if (n == 5) { return choose(5); }
    if (n == 6) { return choose(6); }
    if (n == 7) { return choose(7); }
    if (n == 8) { return choose(8); }
    if (n == 9) { return choose(9); }
    if (n == 10) { return choose(10); }
    if (n == 11) { return choose(11); }
    if (n == 12) { return choose(12); }
    if (n == 13) { return choose(13); }
    if (n == 14) { return choose(14); }
    if (n == 15) { return choose(15); }
    if (n == 16) { return choose(16); }
    if (n <= 20) { return choose(n); }
    if ($) { return choose(20); }
    return 20 + choose(n - 20);
  }

  fun Broken(m: tMutant): bool { return m in cfg.broken; }

  fun AddNode(n: int) {
    process[n] = 0;
    session[n] = 0;
    opening[n] = 0;
    if (Broken(TwoOpensAtOnce) && n != 0) { opening[n + 10] = 0; }
    known[n] = 0;
    holds[n] = 0;
  }

  fun AddPlan(p: int, n: int) {
    home[p] = n;
    sessionOf[p] = 0;
    thread[p] = Idle;
    outcome[p] = NoOutcome;
    at[p] = 0;
    call[p] = NoCall;
    answer[p] = default(tAnswer);
    latePlan[p] = false;
    lateSettle[p] = false;
    unsettled[p] = false;
    done[p] = false;
    carries[p] = 0;
    cut[p] = false;
    lostTo[p] = 0;
    early[p] = 0;
    memory[p] = Unseen;
    result[p] = NoOutcome;
    resultAt[p] = 0;
    letGo[p] = false;
    tookDegraded[p] = false;
    threw[p] = false;
    verdict[p] = NoVerdict;
  }

  fun AddSession(s: int, n: int) {
    sessionNode[s] = n;
    sessionProcess[s] = process[n];
    openCall[s] = Flying;
    lateOpen[s] = false;
    sessionMemory[s] = NotKnown;
    sessionLost[s] = false;
    lowest[s] = 1;
    openWaits[s] = default(set[int]);
    replaces[s] = known[n];
    refusedFor[s] = 0;
  }

  fun AddCatchUp(c: int, n: int) {
    catchUpNode[c] = n;
    step[c] = NotStarted;
    askCall[c] = NoCall;
    settling[c] = 0;
    askSession[c] = 0;
    askAt[c] = 0;
    askRefused[c] = false;
    askHealthy[c] = false;
    asked[c] = false;
    settled[c] = default(set[int]);
    before[c] = default(set[int]);
    acked[c] = default(set[int]);
  }

  // ---- the steps that are enabled ----

  // Commits, LeaderSteps, NodeSteps and CatchUps give the progress: what happens
  // if nothing more goes wrong.
  fun Commits(acts: seq[tAct]): seq[tAct] {
    var p: int;
    foreach (p in keys(thread)) {
      if (thread[p] == Idle && IsNext(p) && (home[p] == 0 || UsableSession(home[p]) != 0)) {
        acts += (sizeof(acts), ("commit starts, plan", p));
      }
      if (call[p] == Flying && thread[p] == Sent) {
        acts += (sizeof(acts), ("leader gets plan", p));
      }
      if (call[p] == Flying && thread[p] == Settling) {
        acts += (sizeof(acts), ("leader gets SETTLE from commit of plan", p));
      }
      if (call[p] == Answered) { acts += (sizeof(acts), ("commit gets the answer, plan", p)); }
      if (call[p] == Dead) { acts += (sizeof(acts), ("commit sees its leader gone, plan", p)); }
      if (thread[p] == Reaching && holds[home[p]] >= at[p]) {
        acts += (sizeof(acts), ("commit returns, node holds plan", p));
      }
    }
    return acts;
  }

  // The threads of a node differ in nothing before they start, so its plans are
  // numbered in the order they start.
  fun IsNext(p: int): bool {
    var q: int;
    q = 1;
    while (q < p) {
      if (home[q] == home[p] && thread[q] == Idle) { return false; }
      q = q + 1;
    }
    return true;
  }

  fun LeaderSteps(acts: seq[tAct]): seq[tAct] {
    var p: int;
    foreach (p in keys(memory)) {
      if (memory[p] == Checked) { acts += (sizeof(acts), ("leader marks as running plan", p)); }
      if (memory[p] == Running) {
        acts += (sizeof(acts), ("leader appends plan", p));
        if (cfg.conflicts && !degraded && Winner() != 0) {
          acts += (sizeof(acts), ("leader refuses with Conflict plan", p));
        }
      }
      if (memory[p] == Throwing || (memory[p] == Appended && (Visible(p) || Broken(AnswerBeforeSync)))) {
        acts += (sizeof(acts), ("apply_batch ends for plan", p));
      }
    }
    if (!degraded && sizeof(file) > visible) {
      acts += (sizeof(acts), ("leader syncs and publishes", 0));
    }
    return acts;
  }

  fun NodeSteps(acts: seq[tAct]): seq[tAct] {
    var n: int;
    var k: int;
    var s: int;
    foreach (n in keys(holds)) {
      if (n == 0) { continue; }
      if (holds[n] < visible) { acts += (sizeof(acts), ("node ingests one write, node", n)); }
    }
    foreach (k in keys(opening)) {
      n = k % 10;
      s = opening[k];
      if (n == 0) { continue; }
      if (s == 0) {
        // "A node opens one session at a time. The other threads wait." Two that
        // do not can refuse each other forever, so the mutant's second one stops.
        if (session[n] == 0 && WantSession(n) > OpensOut(n) && (k < 10 || sizeof(openCall) < 4)) {
          if (cfg.maxOpens > 0 && sizeof(openCall) == cfg.maxOpens) {
            acts += (sizeof(acts), ("calls that wait for a session time out, node", n));
          } else {
            acts += (sizeof(acts), ("node sends OPEN, node", k));
          }
        }
      } else if (openCall[s] == Flying) {
        acts += (sizeof(acts), ("leader gets OPEN of session", s));
      } else if (openCall[s] == Answered) {
        acts += (sizeof(acts), ("node gets the answer to OPEN, node", k));
      } else if (openCall[s] == Dead) {
        acts += (sizeof(acts), ("node sees its leader gone, node", k));
      }
    }
    return acts;
  }

  fun CatchUps(acts: seq[tAct]): seq[tAct] {
    var c: int;
    foreach (c in keys(step)) {
      if (step[c] == NotStarted) { acts += (sizeof(acts), ("catch_up starts", c)); }
      if (step[c] == Working && (session[catchUpNode[c]] != 0 || Broken(CatchUpWithoutSession))) {
        acts += (sizeof(acts), ("catch_up sends the next question", c));
      }
      if (askCall[c] == Flying && step[c] == SettlingOne) {
        acts += (sizeof(acts), ("leader gets SETTLE from catch_up", c));
      }
      if (askCall[c] == Flying && step[c] == Asking) {
        acts += (sizeof(acts), ("leader is asked its position by catch_up", c));
      }
      if (askCall[c] == AtLeader && step[c] == Asking) {
        acts += (sizeof(acts), ("leader ends its answer to catch_up", c));
      }
      if (askCall[c] == Answered) { acts += (sizeof(acts), ("catch_up gets the answer", c)); }
      if (askCall[c] == Dead) { acts += (sizeof(acts), ("catch_up sees its leader gone", c)); }
      if (step[c] == Waiting && (holds[catchUpNode[c]] >= askAt[c] || Broken(CatchUpWithoutWait))) {
        acts += (sizeof(acts), ("catch_up succeeds", c));
      }
    }
    return acts;
  }

  // A request whose caller has gone may still arrive, at any later time or
  // never. So may the word that the node has an outcome, which is a step only
  // while the leader could still be asked about that request: later it changes
  // nothing.
  //
  // A plan brings the lowest number it was sent with, so a late one brings an
  // older number. For every other request, those of commits that are not in the
  // model included, there is the step "leader hears": the leader may receive any
  // value the lowest number has had, at any later time, or never. An older one
  // changes nothing, so of those it is a step only with a plan.
  fun Late(acts: seq[tAct]): seq[tAct] {
    var p: int;
    var s: int;
    foreach (p in keys(thread)) {
      if (latePlan[p]) { acts += (sizeof(acts), ("late plan arrives", p)); }
      if (lateSettle[p]) { acts += (sizeof(acts), ("late SETTLE arrives, plan", p)); }
      if (done[p] && !letGo[p] && (memory[p] == Ended || memory[p] == Refused) && MayStillAsk(p)) {
        acts += (sizeof(acts), ("leader is told the node has the outcome of plan", p));
      }
    }
    foreach (s in keys(lowest)) {
      if (sessionMemory[s] == Open && lowest[s] < HighestSent(s) && LowestMatters(s)) {
        acts += (sizeof(acts), ("leader hears that the lowest number is higher, session", s));
      }
    }
    foreach (s in keys(lateOpen)) {
      if (lateOpen[s]) { acts += (sizeof(acts), ("late OPEN arrives, session", s)); }
    }
    return acts;
  }

  fun MayStillAsk(p: int): bool {
    var c: int;
    foreach (c in keys(step)) {
      if (step[c] == SettlingOne && settling[c] == p) { return true; }
    }
    return latePlan[p] || unsettled[p] || thread[p] == Sent || thread[p] == Settling;
  }

  // "The lowest number in its session whose commit() is still running, or the
  // next one to be used."
  fun Lowest(s: int): int {
    var p: int;
    var number: int;
    p = 1;
    number = 1;
    while (p <= sizeof(thread)) {
      if (sessionOf[p] == s) {
        if (HoldsLowest(p)) { return number; }
        number = number + 1;
      }
      p = p + 1;
    }
    return number;
  }

  fun HoldsLowest(p: int): bool {
    // A plan that is just being sent has no call yet, and counts itself.
    if (Broken(InFlightIsDone) && call[p] != NoCall) { return false; }
    if (Broken(UnsentLeftOut) && thread[p] == Sent && call[p] == Flying) { return false; }
    if (Broken(UnknownHoldsLowest) && unsettled[p]) { return true; }
    return !HasReturned(p);
  }

  // A process that has ended sends nothing more, so a commit() it was in holds
  // the lowest number of its session where it was.
  fun HasReturned(p: int): bool { return thread[p] == Returned && !cut[p]; }

  // The highest lowest number that a request of this session has carried.
  fun HighestSent(s: int): int {
    var i: int;
    var highest: int;
    highest = Lowest(s);
    if (Broken(OtherSessionsNumber)) {
      foreach (i in keys(lowest)) {
        if (sessionNode[i] == sessionNode[s] && Lowest(i) > highest) { highest = Lowest(i); }
      }
    }
    return highest;
  }

  // The request number of a plan that has started: 1, 2, ... in its session.
  fun Number(p: int): int {
    var q: int;
    var number: int;
    q = 1;
    while (q <= p) {
      if (sessionOf[q] == sessionOf[p]) { number = number + 1; }
      q = q + 1;
    }
    return number;
  }

  fun IsLower(p: int): bool {
    return sessionOf[p] != 0 && Number(p) < lowest[sessionOf[p]];
  }

  // A higher lowest number changes something only while a request may still come
  // for one that it passes, or if what the leader remembers is counted.
  fun LowestMatters(s: int): bool {
    var p: int;
    foreach (p in keys(thread)) {
      if (sessionOf[p] == s && !IsLower(p) &&
          (MayStillAsk(p) || ("O10" in cfg.promises && memory[p] != Unseen))) { return true; }
    }
    return false;
  }

  fun Losses(acts: seq[tAct]): seq[tAct] {
    var i: int;
    foreach (i in keys(thread)) {
      if (home[i] != 0 && call[i] != NoCall) {
        if (call[i] != Dead) { acts += (sizeof(acts), ("answer lost to commit of plan", i)); }
        acts += (sizeof(acts), ("deadline passes for commit of plan", i));
        if (thread[i] == Sent && call[i] == Flying) {
          acts += (sizeof(acts), ("transport cannot send plan", i));
        }
      }
      if (thread[i] == Reaching) { acts += (sizeof(acts), ("wait runs out for commit of plan", i)); }
    }
    foreach (i in keys(opening)) {
      if (opening[i] != 0 && openCall[opening[i]] != Dead) {
        acts += (sizeof(acts), ("answer lost to OPEN of node", i));
      }
    }
    foreach (i in keys(step)) {
      if (catchUpNode[i] == 0) { continue; }
      if (askCall[i] != NoCall && askCall[i] != Dead) {
        acts += (sizeof(acts), ("answer lost to catch_up", i));
      }
      if (InCatchUp(i) && step[i] != Waiting) { acts += (sizeof(acts), ("deadline passes for catch_up", i)); }
    }
    return acts;
  }

  // Restarts and failed syncs, and the operator's resume().
  fun Failures(acts: seq[tAct]): seq[tAct] {
    var n: int;
    var kept: int;
    if (nodeCrashes > 0) {
      foreach (n in keys(session)) {
        if (session[n] != 0 || OpensOut(n) != 0) { acts += (sizeof(acts), ("process restarts, node", n)); }
      }
    }
    // How many of the unpublished writes reached the file whole.
    while (kept <= sizeof(file) - visible) {
      if (leaderCrashes > 0 && (sizeof(openCall) > 0 || sizeof(file) > 0)) {
        acts += (sizeof(acts), ("leader restarts, unpublished writes kept:", kept));
      }
      if (replacements > 0 && sizeof(openCall) > 0) {
        acts += (sizeof(acts), ("leader restarts as a follower, unpublished writes kept:", kept));
      }
      if (degraded) { acts += (sizeof(acts), ("resume(), unpublished writes kept:", kept)); }
      kept = kept + 1;
    }
    if (failures > 0 && !degraded && sizeof(file) > visible) {
      acts += (sizeof(acts), ("fdatasync fails, published all the same:", 0));
      acts += (sizeof(acts), ("fdatasync fails, published all the same:", 1));
    }
    return acts;
  }

  fun Take(act: tAct) {
    var what: string;
    what = act.0;
    print format("step: {0} {1}", what, act.1);
    if (TakeCommit(what, act.1)) { return; }
    if (TakeLeader(what, act.1)) { return; }
    if (TakeSession(what, act.1)) { return; }
    if (TakeCatchUp(what, act.1)) { return; }
    assert TakeFault(what, act.1), what;
  }

  fun TakeCommit(what: string, p: int): bool {
    if (what == "commit starts, plan") { StartCommit(p); }
    else if (what == "commit gets the answer, plan") { TakeAnswer(p); }
    else if (what == "commit sees its leader gone, plan") { SendSettle(p); }
    else if (what == "answer lost to commit of plan") { LoseCall(p); }
    else if (what == "deadline passes for commit of plan") { GiveUp(p); }
    else if (what == "transport cannot send plan") { NotSent(p); }
    else if (what == "commit returns, node holds plan") { Back(p, true); }
    else if (what == "wait runs out for commit of plan") {
      Reached("here = false");
      losses = losses - 1;
      if (Broken(HereFalseIsNotApplied)) { outcome[p] = NotApplied; }
      Back(p, false);
    }
    else { return false; }
    return true;
  }

  fun TakeLeader(what: string, p: int): bool {
    if (what == "leader gets plan") {
      latePlan[p] = Broken(TransportDeliversTwice);
      call[p] = AtLeader;
      PlanArrives(p, true);
    }
    else if (what == "late plan arrives") { latePlan[p] = false; PlanArrives(p, false); }
    else if (what == "leader gets SETTLE from commit of plan") { SettleFromCommit(p); }
    else if (what == "late SETTLE arrives, plan") { lateSettle[p] = false; LeaderSettles(p); }
    else if (what == "leader marks as running plan") { memory[p] = Running; }
    else if (what == "leader appends plan") { AppendPlan(p); }
    else if (what == "leader refuses with Conflict plan") { RefusePlan(p); }
    else if (what == "leader syncs and publishes") { visible = sizeof(file); }
    else if (what == "apply_batch ends for plan") { FinishPlan(p); }
    else if (what == "leader is told the node has the outcome of plan") { LetGo(p); }
    else if (what == "leader hears that the lowest number is higher, session") { HearLowest(p, lowest[p] + 1); }
    else { return false; }
    return true;
  }

  fun TakeSession(what: string, a: int): bool {
    if (what == "node sends OPEN, node") { SendOpen(a); }
    else if (what == "leader gets OPEN of session") { OpenArrives(a, true); }
    else if (what == "late OPEN arrives, session") {
      lateOpen[a] = false;
      OpenArrives(a, false);
      if (openCall[a] == NoCall) { replaces[a] = 0; }
    }
    else if (what == "node gets the answer to OPEN, node") { TakeOpen(a); }
    else if (what == "node sees its leader gone, node") { OpenUnanswered(a); }
    else if (what == "calls that wait for a session time out, node") { NoSession(a); }
    else if (what == "answer lost to OPEN of node") { losses = losses - 1; OpenUnanswered(a); }
    else if (what == "node ingests one write, node") { holds[a] = holds[a] + 1; }
    else { return false; }
    return true;
  }

  fun TakeCatchUp(what: string, c: int): bool {
    if (what == "catch_up starts") { StartCatchUp(c); }
    else if (what == "catch_up sends the next question") { NextQuestion(c); }
    else if (what == "leader gets SETTLE from catch_up") { SettleFromCatchUp(c); }
    else if (what == "leader is asked its position by catch_up") { AskArrives(c); }
    else if (what == "leader ends its answer to catch_up") { AskEnds(c); }
    else if (what == "catch_up gets the answer") { TakeAnswerC(c); }
    else if (what == "catch_up sees its leader gone") { AskAgain(c); }
    else if (what == "answer lost to catch_up") { losses = losses - 1; AskAgain(c); }
    else if (what == "deadline passes for catch_up") { losses = losses - 1; AskAgain(c); End(c, Failed); }
    else if (what == "catch_up succeeds") { Succeed(c); }
    else { return false; }
    return true;
  }

  fun TakeFault(what: string, a: int): bool {
    if (what == "process restarts, node") { CrashNode(a); }
    else if (what == "leader restarts, unpublished writes kept:") {
      leaderCrashes = leaderCrashes - 1;
      CrashLeader(a);
    }
    else if (what == "leader restarts as a follower, unpublished writes kept:") {
      replacements = replacements - 1;
      leads = false;
      CrashLeader(a);
    }
    else if (what == "fdatasync fails, published all the same:") { FailFlush(a); }
    else if (what == "resume(), unpublished writes kept:") { Resume(a); }
    else { return false; }
    return true;
  }

  // ---- commit() on the sending node ----

  // "Encode the plan and send it." On the leader: calls apply_batch.
  fun StartCommit(p: int) {
    thread[p] = Sent;
    if (home[p] != 0) {
      sessionOf[p] = UsableSession(home[p]);
      carries[p] = Lowest(sessionOf[p]);
      call[p] = Flying;
    } else {
      call[p] = AtLeader;
      CallApplyBatch(p);
    }
  }

  // "After a lost reply, the thread that sent the plan sends SETTLE."
  fun SendSettle(p: int) {
    thread[p] = Settling;
    call[p] = Flying;
    answer[p] = default(tAnswer);
  }

  fun LeaveInNetwork(p: int) {
    if (call[p] == Flying) {
      if (thread[p] == Sent) { latePlan[p] = true; }
      else { lateSettle[p] = true; }
    }
  }

  // The transport reports Lost: the request may have arrived, or may still.
  fun LoseCall(p: int) {
    losses = losses - 1;
    if (thread[p] == Settling && call[p] == Answered) { Reached("SETTLE sent again"); }
    LeaveInNetwork(p);
    if (Broken(LostIsConflict)) {
      Return(p, Conflict, 0);
    } else if (Broken(PlanSentAgain) && memory[p] == Ended) {
      // A new request for the same plan, with a number of its own.
      memory[p] = Unseen;
      carries[p] = Lowest(sessionOf[p]);
      call[p] = Flying;
      answer[p] = default(tAnswer);
    } else {
      SendSettle(p);
    }
  }

  // The deadline passes: "Unknown is left for the cases where nobody can answer".
  fun GiveUp(p: int) {
    losses = losses - 1;
    LeaveInNetwork(p);
    Return(p, Unknown, 0);
  }

  // "NotApplied. The leader was not reachable." The number is used up.
  fun NotSent(p: int) {
    losses = losses - 1;
    done[p] = true;
    carries[p] = 0;
    Return(p, NotApplied, 0);
  }

  fun TakeAnswer(p: int) {
    var n: int;
    var a: tAnswer;
    n = home[p];
    a = answer[p];
    if ((a.refused && (thread[p] == Sent || Broken(SettleRefuses))) ||
        (a.outcome == Unknown && Broken(AnyUnknownReplaces))) {
      SessionRefused(n, sessionOf[p]);
    }
    if (thread[p] == Settling && a.outcome == Committed) { Reached("lost reply of a write that was applied"); }
    if (a.outcome == Unknown) {
      Promise("O7", sessionLost[sessionOf[p]] || threw[p], p,
        "is Unknown, though the leader never died and no apply_batch it had to call threw");
    }
    done[p] = !a.refused;
    Return(p, a.outcome, a.at);
  }

  // "All threads of a node share one session, and replace it only when the
  // leader refuses it."
  fun SessionRefused(n: int, s: int) {
    if (session[n] == s || Broken(AnyRefusalReplaces)) { session[n] = 0; }
  }

  fun Return(p: int, what: tOutcome, position: int) {
    outcome[p] = what;
    at[p] = position;
    call[p] = NoCall;
    answer[p] = default(tAnswer);
    unsettled[p] = what == Unknown && home[p] != 0;
    // "The node waits for it before returning", both for its write and for what
    // refused its plan.
    if (home[p] != 0 && ((what == Committed && !Broken(HereWithoutWait)) ||
                         (what == Conflict && !Broken(ConflictWithoutWait)))) {
      if (what == Conflict && holds[home[p]] < position) { Reached("Conflict waits for what refused the plan"); }
      thread[p] = Reaching;
    } else {
      Back(p, what == Committed || what == Conflict);
    }
    threw[p] = false;
    tookDegraded[p] = false;
  }

  // commit() returns. What the node holds and what is published only grow, so
  // what `here` and a refusal's position promise is settled at this moment.
  fun Back(p: int, here: bool) {
    thread[p] = Returned;
    if (outcome[p] == Committed && here) {
      Promise("O3", Shows(home[p], p), p, "is not on the node that returned here = true");
    }
    if (outcome[p] == Conflict) {
      Promise("O9", Visible(lostTo[p]) && Position(lostTo[p]) <= at[p], p, "was refused, and its position does not hold what refused it");
      if (here) { Promise("O9", Shows(home[p], lostTo[p]), p, "returned here = true, and the node does not hold what refused it"); }
      lostTo[p] = 0;
      at[p] = 0;
    }
  }

  // ---- the leader: plans ----

  fun PlanArrives(p: int, awaited: bool) {
    var s: tMemory;
    s = sessionMemory[sessionOf[p]];
    if (memory[p] == Refused) { Reached("plan after its SETTLE"); }
    if (s == Closed) { Reached("plan after a newer session"); }
    if (s == NotKnown) { Reached("plan after a leader restart"); }
    if (s == Open) { HearLowest(sessionOf[p], carries[p]); }
    if (!latePlan[p]) { carries[p] = 0; }

    if (s == Closed || (s == NotKnown && !Broken(UnknownSessionTakesPlan))) {
      // "A session the leader does not know, or has ended, gets no new work: a
      // plan in it is NotApplied, since a plan is sent once."
      if (awaited) { Answer(p, (outcome = NotApplied, at = 0, refused = true)); }
    } else if (IsLower(p) && !Broken(LowerNumberTaken)) {
      // "It refuses every plan below it."
      Reached("plan below the lowest number");
      if (awaited) { Answer(p, (outcome = NotApplied, at = 0, refused = false)); }
    } else if (memory[p] != Unseen && !(Broken(RunningNumberTaken) && IsRunning(p))) {
      // "The leader refuses a plan whose number is running, or that it has
      // settled or answered."
      if (IsRunning(p)) { Reached("plan whose number is running"); }
      if (awaited) { Answer(p, (outcome = NotApplied, at = 0, refused = false)); }
    } else if (Broken(AcceptInTwoSteps)) {
      memory[p] = Checked;
    } else {
      Promise("O8", s == Open, p, "starts in a session that is not open");
      CallApplyBatch(p);
    }
  }

  // "A leader that is degraded answers NotApplied without calling apply_batch."
  fun CallApplyBatch(p: int) {
    if (degraded && !Broken(DegradedTakesPlan)) {
      Reached("plan refused by a degraded leader");
      EndRequest(p, NotApplied, 0);
    } else {
      memory[p] = Running;
      tookDegraded[p] = degraded;
      if (Broken(ConflictPositionFirst)) { early[p] = visible; }
    }
  }

  // "A plan that lost to a write not yet published waits for that write to be
  // published" (CONTRACT.md), so a plan conflicts only with a published one. Of
  // these, the last is the one that asks most of the position.
  fun Winner(): int {
    if (Broken(ConflictWithUnpublished) && sizeof(file) > 0) { return file[sizeof(file) - 1]; }
    if (visible > 0) { return file[visible - 1]; }
    return 0;
  }

  // "After the refusal the leader takes its position."
  fun RefusePlan(p: int) {
    lostTo[p] = Winner();
    if (Broken(ConflictPositionFirst)) { EndRequest(p, Conflict, early[p]); }
    else { EndRequest(p, Conflict, visible); }
  }

  fun Answer(p: int, a: tAnswer) {
    answer[p] = a;
    call[p] = Answered;
  }

  // apply_batch, up to the append. It throws DbDegraded if another write failed
  // since the plan was accepted.
  fun AppendPlan(p: int) {
    if (degraded) {
      memory[p] = Throwing;
    } else {
      file += (sizeof(file), p);
      memory[p] = Appended;
    }
  }

  // The fdatasync that covers every write appended so far fails. 1: "a write
  // whose file rotation failed after the write itself was synced is visible and
  // still thrown" (CONTRACT.md).
  fun FailFlush(published: int) {
    var p: int;
    failures = failures - 1;
    degraded = true;
    foreach (p in keys(thread)) {
      if (memory[p] == Appended && !Visible(p)) { memory[p] = Throwing; }
    }
    if (published == 1) { visible = sizeof(file); }
  }

  // "std::invalid_argument means nothing was written, and anything else is
  // Unknown, even if the engine is healthy again by the time it is looked at."
  fun FinishPlan(p: int) {
    if (memory[p] == Appended) {
      EndRequest(p, Committed, Position(p));
    } else {
      threw[p] = !tookDegraded[p] && thread[p] != Returned;
      if (Broken(ThrowIsNotApplied)) { EndRequest(p, NotApplied, 0); }
      else { EndRequest(p, Unknown, 0); }
    }
  }

  // The outcome exists: everyone who waits for this request is answered.
  fun EndRequest(p: int, what: tOutcome, position: int) {
    var i: int;
    memory[p] = Ended;
    result[p] = what;
    resultAt[p] = position;
    if (Broken(WaitersForgotten) && thread[p] != Sent) { return; }
    if (call[p] == AtLeader) {
      Answer(p, (outcome = what, at = position, refused = false));
      if (Broken(OutcomeDroppedWhenAnswered)) { LetGo(p); }
    }
    foreach (i in keys(step)) {
      if (step[i] == SettlingOne && askCall[i] == AtLeader && settling[i] == p) {
        askCall[i] = Answered;
      }
    }
    foreach (i in keys(openCall)) {
      if (p in openWaits[i]) {
        openWaits[i] -= (p);
        if (sizeof(openWaits[i]) == 0 && openCall[i] == AtLeader) { AnswerOpen(i); }
      }
    }
    // The lowest number passed it while it ran.
    if (IsLower(p) && !Broken(PassedWhileRunningIsKept)) { Forget(p); }
  }

  // "What reached the file is kept; what did not is cut" (CONTRACT.md).
  fun Recover(kept: int) {
    while (sizeof(file) > visible + kept) { file -= (sizeof(file) - 1); }
    visible = sizeof(file);
    degraded = false;
  }

  fun Resume(kept: int) {
    if (kept > 0) { Reached("resume() keeps a thrown write"); LateThrown(kept); }
    else if (sizeof(file) > visible) { Reached("resume() cuts a thrown write"); }
    Recover(kept);
  }

  // The exception to "not after the OPEN that ended it is answered": the request
  // has ended with a throw, and its write appears later.
  fun LateThrown(kept: int) {
    var i: int;
    var s: int;
    i = visible;
    while (i < visible + kept) {
      s = sessionOf[file[i]];
      if (s != 0 && sessionMemory[s] == Closed && session[sessionNode[s]] != 0) {
        Reached("resume() keeps a write of an ended session, after the OPEN was answered");
      }
      i = i + 1;
    }
  }

  // The leader's process ends and starts again, as the leader or as a follower
  // of a new one, which then holds all that this one had. Its log stays, its memory does
  // not, and the calls it was serving get no answer.
  fun CrashLeader(kept: int) {
    var i: int;
    if (kept > 0) { Reached("write in flight kept by a leader restart"); }
    else if (sizeof(file) > visible) { Reached("write in flight cut by a leader restart"); }
    Recover(kept);
    foreach (i in keys(thread)) {
      memory[i] = Unseen;
      letGo[i] = false;
      result[i] = NoOutcome;
      resultAt[i] = 0;
      if (thread[i] != Reaching && answer[i].outcome != Conflict) { lostTo[i] = 0; }
      if (thread[i] == Sent || thread[i] == Settling) {
        if (home[i] == 0) { Return(i, Unknown, 0); }
        else if (call[i] == AtLeader) { call[i] = Dead; }
      }
    }
    foreach (i in keys(openCall)) {
      sessionLost[i] = sessionLost[i] || sessionMemory[i] != NotKnown;
      sessionMemory[i] = NotKnown;
      lowest[i] = 1;
      openWaits[i] = default(set[int]);
      if (openCall[i] == AtLeader) { openCall[i] = Dead; }
    }
    foreach (i in keys(step)) {
      if (catchUpNode[i] == 0 && InCatchUp(i)) { askCall[i] = NoCall; End(i, Failed); }
      if (askCall[i] == AtLeader) { askCall[i] = Dead; }
    }
  }

  // ---- the leader: SETTLE ----

  fun SettleFromCommit(p: int) {
    var a: (waits: bool, answer: tAnswer);
    a = LeaderSettles(p);
    if (a.waits) { call[p] = AtLeader; }
    else { Answer(p, a.answer); }
  }

  fun LeaderSettles(p: int): (waits: bool, answer: tAnswer) {
    var s: tMemory;
    s = sessionMemory[sessionOf[p]];
    if (s == NotKnown) { Reached("SETTLE after a leader restart"); }
    if (s == Closed) { Reached("SETTLE in a closed session"); }
    if (s != Open) {
      // "A SETTLE in it is Unknown: the write may be in the log of a leader that
      // restarted before it could answer." So must be the "not the leader" of one
      // that does not lead any more.
      if (!leads) {
        Reached("SETTLE at a leader that was replaced");
        if (Broken(NotLeaderSaysNotApplied)) {
          return (waits = false, answer = (outcome = NotApplied, at = 0, refused = true));
        }
      }
      if ((s == NotKnown && Broken(UnknownSessionSaysNotApplied)) ||
          (s == Closed && Broken(EndedSessionSaysNotApplied))) {
        return (waits = false, answer = (outcome = NotApplied, at = 0, refused = true));
      }
      return (waits = false, answer = (outcome = Unknown, at = 0, refused = true));
    }
    if (IsRunning(p) && !(Broken(LowestBeforeRunning) && IsLower(p))) {
      // "A SETTLE for a request that is running waits for it, also below that
      // number."
      if (IsLower(p)) { Reached("SETTLE below the lowest number finds the request running"); }
      else { Reached("SETTLE finds the request running"); }
      if (Broken(SettleIgnoresRunning)) {
        return (waits = false, answer = (outcome = NotApplied, at = 0, refused = false));
      }
      return (waits = true, answer = default(tAnswer));
    }
    if (letGo[p] || IsLower(p)) {
      // "One for an outcome already let go of is Unknown."
      if (IsLower(p)) { Reached("SETTLE below the lowest number"); }
      else { Reached("SETTLE after its outcome was let go"); }
      if (Broken(LetGoSaysNotApplied)) {
        return (waits = false, answer = (outcome = NotApplied, at = 0, refused = false));
      }
      return (waits = false, answer = (outcome = Unknown, at = 0, refused = false));
    }
    if (memory[p] == Ended) {
      // "If the leader has the outcome, it answers with it."
      return (waits = false, answer = (outcome = result[p], at = resultAt[p], refused = false));
    }
    // "If the request never arrived, the leader records that it must be refused
    // if it does, and answers NotApplied."
    if (memory[p] == Unseen && !Broken(SettleForgets)) { memory[p] = Refused; }
    return (waits = false, answer = (outcome = NotApplied, at = 0, refused = false));
  }

  // The outcome is kept "until the lowest number the node sends has passed it".
  // Here the leader may also let go of it as soon as the node has it, which is a
  // step more and none less than the text has. "Letting go of an outcome does not
  // let go of its number."
  fun LetGo(p: int) {
    if ((Broken(NumberAboveLowestForgotten) && memory[p] == Refused) ||
        (Broken(AnsweredNumberReleased) && memory[p] == Ended)) {
      Forget(p);
    } else {
      letGo[p] = true;
      result[p] = NoOutcome;
      resultAt[p] = 0;
    }
  }

  // "Requests arrive in any order, so the leader goes by the highest such number
  // it has received in that session. It refuses every plan below it, and forgets
  // the numbers and outcomes there."
  fun HearLowest(s: int, number: int) {
    var p: int;
    if (number < lowest[s]) {
      Reached("a lowest number older than one received before");
      if (!Broken(OlderNumberLowers)) { return; }
    }
    lowest[s] = number;
    foreach (p in keys(thread)) {
      if (sessionOf[p] == s && IsLower(p) && !IsRunning(p)) { Forget(p); }
    }
  }

  fun Forget(p: int) {
    memory[p] = Unseen;
    result[p] = NoOutcome;
    resultAt[p] = 0;
    letGo[p] = false;
  }

  // ---- sessions ----

  fun UsableSession(n: int): int {
    if (session[n] == 0 && Broken(PlanBeforeOpenAnswered)) { return opening[n]; }
    return session[n];
  }

  // The threads of the node that need a session to go on.
  fun WantSession(n: int): int {
    var i: int;
    var want: int;
    foreach (i in keys(thread)) {
      if (home[i] == n && thread[i] == Idle) { want = want + 1; }
    }
    foreach (i in keys(step)) {
      if (catchUpNode[i] == n && step[i] == Working && !Broken(CatchUpWithoutSession)) { want = want + 1; }
    }
    return want;
  }

  fun OpensOut(n: int): int {
    var k: int;
    var out: int;
    foreach (k in keys(opening)) {
      if (k % 10 == n && opening[k] != 0) { out = out + 1; }
    }
    return out;
  }

  // "A node opens a session with the leader, named by a random id." A node needs
  // one at the start, after each restart of its own or the leader's, and after a
  // lost OPEN. Each of these can cost one more: an OPEN from before it that gets
  // the new one refused.
  fun SendOpen(k: int) {
    var s: int;
    var n: int;
    n = k % 10;
    s = sizeof(openCall) + 1;
    assert Broken(TwoOpensAtOnce) ||
      s <= 2 * (sizeof(holds) * (1 + cfg.leaderCrashes) + cfg.nodeCrashes + cfg.losses) +
        cfg.replacements * (sizeof(thread) + sizeof(step)),
      "O6 the nodes open more sessions than the faults account for";
    AddSession(s, n);
    opening[k] = s;
  }

  fun OpenArrives(s: int, awaited: bool) {
    var n: int;
    var i: int;
    var open: int;
    n = sessionNode[s];
    foreach (i in keys(openCall)) {
      if (i != s && SameId(sessionNode[i], n) && sessionMemory[i] == Open) { open = i; }
    }
    if (open > s) {
      if (sessionProcess[s] == sessionProcess[open]) { Reached("OPEN after a later one of its process"); }
      else { Reached("OPEN after one of a later process"); }
    }
    if (sessionMemory[s] != NotKnown) {
      // Only when one OPEN is sent twice: this id was opened before.
      if (awaited) { openCall[s] = Answered; refusedFor[s] = open; }
      return;
    }
    if (!leads) {
      // "A node that does not lead answers every request", this one too, with "not
      // the leader".
      if (awaited) { openCall[s] = Answered; refusedFor[s] = -1; }
      return;
    }
    // "If the leader has another one open for that node, it refuses and answers
    // with that one's id."
    if (open != 0 && open != replaces[s] && !Broken(OpenNamesNothing)) {
      Reached("OPEN refused, it names another session");
      if (awaited) { openCall[s] = Answered; refusedFor[s] = open; }
      return;
    }
    // "Opening a session refuses the same node's earlier ones from that moment,
    // and is answered once their running requests have ended."
    sessionMemory[s] = Open;
    foreach (i in keys(thread)) {
      if (SameId(home[i], n) && sessionOf[i] != s && IsRunning(i) && awaited &&
          !Broken(OpenAnswersAtOnce) && !(Broken(OpenIgnoresThrowing) && memory[i] == Throwing) &&
          (!Broken(OpenWaitsForLastOnly) || sessionOf[i] == open)) {
        openWaits[s] += (i);
      }
    }
    if (!Broken(OpenEndsNothing) && !Broken(OpenEndsWhenAnswered)) { CloseOthers(s); }
    if (awaited) {
      if (sizeof(openWaits[s]) == 0) {
        AnswerOpen(s);
      } else {
        Reached("OPEN finds a request running");
        openCall[s] = AtLeader;
      }
    }
  }

  // The leader knows a node by its id: "an id belongs to one running process".
  fun SameId(n: int, m: int): bool {
    return n == m || (Broken(TwoProcessesOneId) && n != 0 && m != 0);
  }

  fun CloseOthers(s: int) {
    var i: int;
    foreach (i in keys(openCall)) {
      if (i != s && SameId(sessionNode[i], sessionNode[s]) && sessionMemory[i] == Open) {
        sessionMemory[i] = Closed;
        lowest[i] = 1;
      }
    }
  }

  // "One that was running when the session was ended may still be applied, but
  // not after the OPEN that ended it is answered."
  fun AnswerOpen(s: int) {
    var p: int;
    foreach (p in keys(thread)) {
      if (SameId(home[p], sessionNode[s]) && sessionOf[p] != s) {
        Promise("O8", !IsRunning(p), p, "still runs, and the OPEN that ended its session is answered");
      }
    }
    if (Broken(OpenEndsWhenAnswered)) { CloseOthers(s); }
    openCall[s] = Answered;
  }

  fun TakeOpen(k: int) {
    var s: int;
    var n: int;
    s = opening[k];
    n = k % 10;
    opening[k] = 0;
    openCall[s] = NoCall;
    if (refusedFor[s] == -1) {
      NoSession(n);
    } else if (refusedFor[s] != 0) {
      // "And the node opens again, naming it."
      if (!Broken(RefusalHidesId)) { known[n] = refusedFor[s]; }
    } else {
      known[n] = s;
      session[n] = s;
    }
    refusedFor[s] = 0;
    replaces[s] = 0;
  }

  // "Not the leader", or the deadline passed with no session. Nothing was sent,
  // so commit() is NotApplied. catch_up() is empty.
  fun NoSession(n: int) {
    var i: int;
    foreach (i in keys(thread)) {
      if (home[i] == n && thread[i] == Idle) { Return(i, NotApplied, 0); }
    }
    foreach (i in keys(step)) {
      if (catchUpNode[i] == n && step[i] == Working) { End(i, Failed); }
    }
  }

  // "An OPEN that got no answer is not sent again: the next one has a new id."
  // It may still arrive.
  fun OpenUnanswered(k: int) {
    var s: int;
    s = opening[k];
    if (openCall[s] != Flying) { Reached("answer to an OPEN lost"); }
    GiveUpOpen(k);
    if (Broken(OpenSentAgain)) { opening[k] = s; openCall[s] = Flying; }
  }

  fun GiveUpOpen(k: int) {
    var s: int;
    s = opening[k];
    if (openCall[s] == Flying) { lateOpen[s] = true; }
    else if (!Broken(OpenSentAgain)) { replaces[s] = 0; }
    refusedFor[s] = 0;
    openCall[s] = NoCall;
    openWaits[s] = default(set[int]);
    opening[k] = 0;
  }

  // The process ends and another starts: "a node that has just started". What
  // it had sent stays in the network. A commit() it was in never returned, so
  // the application knows as little as after Unknown.
  fun CrashNode(n: int) {
    var i: int;
    nodeCrashes = nodeCrashes - 1;
    foreach (i in keys(thread)) {
      if (home[i] == n) {
        if (thread[i] != Idle && thread[i] != Returned) {
          LeaveInNetwork(i);
          Return(i, Unknown, 0);
          cut[i] = true;
        }
        unsettled[i] = false;
      }
    }
    if (opening[n] != 0) { GiveUpOpen(n); }
    foreach (i in keys(step)) {
      if (catchUpNode[i] != n || !InCatchUp(i)) { continue; }
      if (step[i] == Waiting) {
        // The caller has kept the position, and wait() for it completes the call.
        Reached("position of catch_up kept over a restart of the node");
      } else {
        AskAgain(i);
        End(i, Failed);
      }
    }
    process[n] = process[n] + 1;
    session[n] = 0;
    known[n] = 0;
  }

  // ---- catch_up() ----

  fun StartCatchUp(c: int) {
    var p: int;
    foreach (p in keys(thread)) {
      if (outcome[p] == Unknown && home[p] == catchUpNode[c]) { before[c] += (p); }
      if (outcome[p] == Committed) { acked[c] += (p); }
    }
    if (catchUpNode[c] != 0) {
      step[c] = Working;
    } else {
      // The leader asks itself.
      step[c] = Asking;
      LeaderLooks(c);
      if (askCall[c] == Answered) { TakeAnswerC(c); }
    }
  }

  // "Settle first every request whose commit() has returned Unknown", then ask
  // for the position, "in an open session".
  fun NextQuestion(c: int) {
    var p: int;
    var next: int;
    var n: int;
    n = catchUpNode[c];
    if (!Broken(CatchUpWithoutSettle) && (!Broken(AskBeforeSettle) || asked[c])) {
      foreach (p in keys(thread)) {
        if (next == 0 && home[p] == n &&
            (unsettled[p] || (Broken(CatchUpSettlesAll) && !(p in settled[c]) &&
              (thread[p] == Sent || thread[p] == Settling)))) {
          next = p;
        }
      }
    }
    if (next != 0) {
      step[c] = SettlingOne;
      settling[c] = next;
      askCall[c] = Flying;
    } else if (asked[c]) {
      step[c] = Waiting;
    } else {
      step[c] = Asking;
      askSession[c] = session[n];
      askCall[c] = Flying;
    }
  }

  fun SettleFromCatchUp(c: int) {
    var a: (waits: bool, answer: tAnswer);
    a = LeaderSettles(settling[c]);
    if (a.waits) {
      askCall[c] = AtLeader;
    } else {
      if (a.answer.outcome == Unknown) { Reached("SETTLE of catch_up answered Unknown"); }
      askCall[c] = Answered;
      askRefused[c] = a.answer.refused;
    }
  }

  // "The leader refuses the question in a session that is not open." One that
  // does not lead any more refuses it in any.
  fun AskArrives(c: int) {
    if (!leads || (!Broken(AskInAnySession) && !Broken(CatchUpWithoutSession) &&
                   sessionMemory[askSession[c]] != Open)) {
      Reached("question refused, its session is not open");
      askRefused[c] = true;
      askCall[c] = Answered;
      return;
    }
    LeaderLooks(c);
  }

  // "The leader checks that it is healthy first, and takes its position after."
  fun LeaderLooks(c: int) {
    askCall[c] = AtLeader;
    if (Broken(PositionFirst)) {
      askAt[c] = visible;
    } else {
      askHealthy[c] = !degraded || Broken(AskAnyLeader);
      if (!askHealthy[c]) { askCall[c] = Answered; }
    }
  }

  fun AskEnds(c: int) {
    if (Broken(PositionFirst)) { askHealthy[c] = !degraded; }
    else { askAt[c] = visible; }
    askCall[c] = Answered;
    if (catchUpNode[c] == 0) {
      TakeAnswerC(c);
      if (step[c] == Waiting) { Succeed(c); }
    }
  }

  fun TakeAnswerC(c: int) {
    var n: int;
    var p: int;
    n = catchUpNode[c];
    askCall[c] = NoCall;
    if (step[c] == SettlingOne) {
      p = settling[c];
      unsettled[p] = false;
      if (Broken(CatchUpSettlesAll)) { settled[c] += (p); }
      if (askRefused[c]) {
        if (Broken(SettleRefuses)) { SessionRefused(n, sessionOf[p]); }
      } else {
        done[p] = true;
      }
      settling[c] = 0;
      step[c] = Working;
    } else if (askRefused[c]) {
      SessionRefused(n, askSession[c]);
      step[c] = Working;
    } else if (!askHealthy[c]) {
      Reached("catch_up refused by a degraded leader");
      End(c, Failed);
    } else if (Broken(AskBeforeSettle)) {
      asked[c] = true;
      step[c] = Working;
    } else {
      step[c] = Waiting;
    }
    askRefused[c] = false;
    askHealthy[c] = false;
    askSession[c] = 0;
  }

  // The call went without an answer; catch_up() asks again while it has time.
  fun AskAgain(c: int) {
    if (step[c] == SettlingOne && askCall[c] == Flying) {
      lateSettle[settling[c]] = true;
    }
    askCall[c] = NoCall;
    settling[c] = 0;
    if (!asked[c]) { askAt[c] = 0; }
    askSession[c] = 0;
    askRefused[c] = false;
    askHealthy[c] = false;
    step[c] = Working;
  }

  // The node has reached the position: catch_up() returns it. What it shows of
  // the writes whose fate was not known is now conclusive.
  fun Succeed(c: int) {
    var p: int;
    var n: int;
    n = catchUpNode[c];
    foreach (p in keys(thread)) {
      if (Broken(RunningCatchUpCounts) && outcome[p] == Unknown && home[p] == n) { before[c] += (p); }
      if (p in before[c]) {
        if (Shows(n, p)) { Reached("Unknown, then present"); verdict[p] = SeenPresent; }
        else { Reached("Unknown, then absent"); if (verdict[p] == NoVerdict) { verdict[p] = SeenAbsent; } }
      }
      if (p in acked[c]) {
        Promise("O5", Shows(n, p), p, "was acknowledged and catch_up() misses it");
        if (home[p] != n) { Reached("catch_up holds a write of another node"); }
      }
      if (outcome[p] == Unknown && home[p] == n && !(p in before[c])) { Reached("Unknown returned while catch_up runs"); }
      if (home[p] == n && IsRunning(p) && thread[p] == Sent) { Reached("catch_up succeeds while a commit runs"); }
    }
    End(c, Succeeded);
  }

  fun End(c: int, how: tCatchUpStep) {
    step[c] = how;
    askAt[c] = 0;
    before[c] = default(set[int]);
    acked[c] = default(set[int]);
  }

  // ---- reading the state ----

  fun IsRunning(p: int): bool {
    return memory[p] == Running || memory[p] == Appended || memory[p] == Throwing;
  }

  fun InCatchUp(c: int): bool {
    return step[c] != NotStarted && step[c] != Succeeded && step[c] != Failed;
  }

  // The position of a plan's write, 0 if it is not in the file.
  fun Position(p: int): int {
    var i: int;
    while (i < sizeof(file)) {
      if (file[i] == p) { return i + 1; }
      i = i + 1;
    }
    return 0;
  }

  fun Visible(p: int): bool {
    var i: int;
    i = Position(p);
    return i != 0 && i <= visible;
  }

  // Whether a read on this node sees the write.
  fun Shows(n: int, p: int): bool {
    var i: int;
    i = Position(p);
    if (n == 0) { return i != 0 && i <= visible; }
    return i != 0 && i <= holds[n];
  }

  // ---- what must hold ----

  // O1  A plan reported NotApplied or Conflict is never in the log.
  // O2  No plan is in the log twice.
  // O3  Committed: it is in the log at that position, and here = true means the
  //     node holds it. The second half is in Back.
  // O4  Unknown, then a catch_up() that began later and succeeded: whether the
  //     node shows the write does not change again. In Succeed.
  // O5  A catch_up() that succeeds holds every write acknowledged before it
  //     began. In Succeed.
  // O6  No state is stuck: when only late messages and faults are left, every
  //     commit() and catch_up() has returned. And the number of OPENs is bounded.
  //     A cycle of other steps would not be seen.
  // O7  Unknown only if the leader died, the deadline passed, or apply_batch
  //     threw, called on a leader that was healthy. In TakeAnswer.
  // O8  No request starts in a session that is not open, and none still runs
  //     when the OPEN that ended its session is answered. In PlanArrives and
  //     AnswerOpen.
  // O9  Conflict: what refused the plan is published at or before its position,
  //     and here = true means the node holds it. In Back.
  // O10 Once the leader has received the latest lowest number, it remembers no
  //     request, but one that still runs, from before the first commit() of the
  //     session that has not returned. Only the rows that ask for it check it.
  fun CheckOutcomes() {
    var p: int;
    var i: int;
    var seen: set[int];
    while (i < visible) {
      if (file[i] in seen) { Promise("O2", false, file[i], "is in the log twice"); }
      seen += (file[i]);
      i = i + 1;
    }
    foreach (p in keys(thread)) {
      if (outcome[p] == NotApplied || outcome[p] == Conflict) {
        Promise("O1", !(p in seen), p, "was reported as not applied and is in the log");
      }
      if (outcome[p] == Committed) {
        Promise("O3", at[p] == Position(p) && at[p] <= visible, p, "is not in the log where commit() said");
      }
      if (verdict[p] == SeenAbsent) { Promise("O4", !Shows(home[p], p), p, "was absent after catch_up() and is there now"); }
      if (verdict[p] == SeenPresent) { Promise("O4", Shows(home[p], p), p, "was there after catch_up() and is not now"); }
    }
    if ("O10" in cfg.promises) { CheckRemembered(); }
  }

  fun CheckRemembered() {
    var s: int;
    var p: int;
    var kept: int;
    foreach (s in keys(lowest)) {
      if (sessionMemory[s] == Open && lowest[s] >= Lowest(s)) {
        kept = 0;
        p = 1;
        while (p <= sizeof(thread) && (sessionOf[p] != s || HasReturned(p))) {
          if (sessionOf[p] == s && memory[p] != Unseen && !IsRunning(p)) { kept = kept + 1; }
          p = p + 1;
        }
        assert kept <= cfg.mayKeep, format("O10 the leader remembers {0} requests it has no use for", kept);
      }
    }
  }

  fun Promise(name: string, kept: bool, p: int, what: string) {
    assert kept || !(name in cfg.promises), format("{0} plan {1} {2}", name, p, what);
  }

  // No step is left but late messages and faults.
  fun CheckNothingStuck() {
    var i: int;
    foreach (i in keys(thread)) {
      assert thread[i] == Returned, format("O6 the commit of plan {0} is stuck", i);
    }
    foreach (i in keys(step)) {
      assert !InCatchUp(i) && step[i] != NotStarted, format("O6 catch_up {0} is stuck", i);
    }
  }

  // A "reach" row denies one situation, and must fail.
  fun Reached(situation: string) {
    assert cfg.deny != situation, format("reach {0}", situation);
  }
}

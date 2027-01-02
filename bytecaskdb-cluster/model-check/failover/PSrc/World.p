// SPDX-License-Identifier: MIT
// The whole system in one machine that takes one enabled step at a time. Each
// step is one atomic action of the protocol: one engine call, one operation on
// the store, or one message handled.
//
// The steps are grouped by who takes them: the chooser, the leader, a follower, a
// client, crashes, the operator. Each group begins with a function ...Steps() that
// says which of its steps are possible now; the steps themselves follow. Then
// come what a read shows, vacuum, the end of the failures, and what only the
// checker needs.
//
// What a message carries is fixed when it is sent; a message not yet handled
// may wait for any time or for ever, so loss needs no step of its own. A node
// that is down is a node that takes no step, and what it forgets is forgotten
// when it starts.
//
// There are c.nodes nodes, three but in the rows of PTst/FiveNodes.p and
// PTst/Members.p. All are members where c.changes is 0. The operator's steps are written
// for three, but for what he takes when the record is lost.

event eStep;

machine World {
  var c: tCfg;

  // The term record, changed by compare-and-swap.
  var recTerm: int;                 // the highest term
  var named: map[int, int];         // term -> the node named to lead it
  var registered: map[int, int];    // marker -> the term it was registered for (live TermRecord::markers)
  var everRegistered: set[int];     // ghost: every marker ever registered (for reachability checks)
  var known: map[int, int];         // the same as it was when recTerm was raised: what its choosers read
  var inFlight: map[int, int];      // a registration still on its way
  // Its list. Empty where nothing changes it: every node is a member.
  var members: seq[bool];
  var earlier: seq[bool];           // the list before the last change, empty for none
  var changing: map[int, bool];     // a change on its way, which adds or removes this node
  var settled: bool;                // LostSettledList: a majority of the new list has all that was acknowledged

  // On each node's disk.
  var log: seq[seq[int]];
  // > [cluster] "A node has data when its directory holds a complete database."
  var has: seq[bool];
  var dropped: seq[int];            // the highest retain_after a vacuum used here
  var vfloor: seq[int];             // the highest vacuum_floor recorded in data files here
  var unclampedDrop: seq[bool];     // VacuumUnclamped: vacuum dropped entries in (shows, retain_after] above vfloor
  var copy: map[int, tCopy];        // a directory beside its own

  // In each node's memory.
  var term: seq[int];               // it refuses everything below
  var role: seq[tRole];
  var leads: seq[int];              // the term it promotes for or leads, 0 for none
  var tried: seq[int];              // the last term this process was promoted for
  var reported: seq[seq[int]];      // of a leader: the position each node has reported in this term
  var shows: seq[int];              // the position its readers see, -1 for none
  var snaps: seq[seq[seq[int]]];    // the snapshots it has taken and not shown yet
  var bound: seq[int];              // the highest retain_after a leader has sent it
  var carries: seq[int];            // the committed position its next pull carries. Kept if c.idle
  var hidden: map[int, seq[int]];   // a degraded node: what it was writing, in the file and unseen
  var doubted: map[int, bool];      // with c.goesOn: its engine failed while it led, and it has ingested nothing since
  var toldLast: map[int, int];      // ToldOnce, MovedWhileWaiting: what the leader compares with instead
  // Of a leader: its list, if the record has another one that it does not know of.
  var behind: map[int, seq[bool]];
  // Of(n, x): the leader x is adding node n. The end of the copy it gave it, 0 before.
  var joining: map[int, int];
  // What it knows to be committed, while a new list has reached less.
  var kept: map[int, int];
  // Of a leader: the list in an answer of the record that it has not used yet.
  var answers: map[int, seq[bool]];
  // Outside the list, and nobody adds it. True if it was a member: its process may still run
  // (c.running).
  var stopped: map[int, bool];

  // Messages.
  var promises: map[int, bool];      // for the current term: Of(node, rank)
  var pulls: map[int, tPull];        // Of(node, term)
  var slices: map[int, tSlice];     // the replies to pulls. The model sends the whole log up to the cut

  // The one question in progress, and the one plan whose reply is lost.
  var q: tQuestion;
  var plan: tPlan;
  var verdict: int;                 // what the read after catch_up() said of it: 1 absent, 2 there

  // An application's snapshot from db(). It may go to any node, and outlive the one it is from.
  var base: seq[int];
  var baseAt: tKept;                // Placed: the plan on it is in some leader's log
  var baseBy: int;                  // the node that has checked the plan while it led, and not applied it yet
  var waited: tWaited;              // what wait() said of it
  var asksForWait: bool;            // the question in progress was asked by wait(), or after it was called

  // The log of the caller when its commit() returned Committed with Ack::Caller: the write is the
  // last entry. Empty before, and once a failover was allowed to lose it.
  var called: seq[int];
  var hasCalled: bool;
  var calledBy: int;                // the node it returned on; not with c.fold

  // Of a leader that hands over: the node it has chosen.
  var handing: map[int, int];
  // For the properties: who raised the term to hand over, to whom, and the log it had.
  var handedTerm: int; var handedTo: int; var handed: seq[int];
  var saidNotLeading: bool;         // that leader has answered NotLeading, and does not lead in the next term

  // Messages that will be delivered a second time.
  var pullsAgain: map[int, tPull];
  var slicesAgain: map[int, tSlice];
  var copiesAgain: map[int, tCopy]; // the request; the answer that it had is for CopyAnswered only

  // How much has happened, against the limits in c.
  var writes: int; var markers: int; var restarts: int; var losses: int;
  var fails: int; var throws: int; var asks: int; var vacuums: int; var changes: int; var hands: int; var repeats: int;
  var forgets: int; var slowReads: int; var calls: int;
  // With c.told, what the operator has noted: the list of the last Done, the one before that
  // change, and the one that was asked for since. Empty for none.
  var noted: seq[bool]; var notedBefore: seq[bool]; var wanted: seq[bool];
  var undoing: bool;                // he has made the opposite call since, once
  var startedAgain: bool;
  var openedAgain: bool;            // the operator found a majority with data
  // With c.olds: the record that is in use was made by the operator.
  var above: int;                   // the term before its first one
  var gated: bool;                  // the controllers are not started yet
  var mayStart: bool;               // the chosen leader has said that its marker is committed
  var redone: bool;                 // he has begun again once, before he started them
  var missed: int;                  // c.missed: 1 + the node that he did not stop, within his one step
  var heldBack: int;                // 1 + the node that he does not start before the controllers, 0 for none
  var over: bool;                   // the failures have ended, or the record is lost: nothing follows

  // For the properties only.
  var acked: seq[int];              // the longest history acknowledged
  var shown: seq[int];              // the longest history shown and not acknowledged
  var seen: seq[int];               // the furthest position each node has shown
  var top: seq[int];                // the log of the last registered leader, then
  var topTerm: int;
  var ghost: int;                   // variants: -1 once they did their one wrong thing. RcCopiedVotes: 2n + 1.
                                    // The other rows that deny say where they set it
  var oldMachine: map[int, seq[int]]; // OldMachineReturns, ..Emptied: the directory of the machine that was replaced
  var decided: int;                 // DisksLostRunning, LostRunning: 1 + the node the operator took when he read the logs
  var oldTerm: int; var oldRegistered: map[int, int]; // LostChooserRuns: the record that was lost

  var readBefore: map[int, int];    // PullAcrossSwap, PromiseAcrossSwap: a position that a node has read and not reported yet

  var todo: seq[tStep];             // for Possible() only

  start state Running {
    entry (cfg: tCfg) {
      var i: int;
      c = cfg;
      assert (c.nodes == 3 && c.changes == 0) || !(c.disks || c.unfit || c.fresh > 0),
        "written for three members";
      assert c.nodes == 3 || c.changes > 0 || c.rest || !(c.lost || c.again), "written for three members, or a list";
      assert !(c.slow > 0 || c.told) || !(c.again || c.goesOn), "not written for this together";
      assert !c.hand || c.changes == 0, "written for a list that stays";
      assert !(c.again || c.disks) || !(c.base || c.hands > 0 || c.repeats > 0), "not written for a new record";
      Begin();
      // A long run-up is given as steps, each of which has to be possible.
      while (i < sizeof(c.script)) {
        if (c.script[i].what != kCheckShows) {
          assert c.script[i] in Possible(), format("the script's step {0} is not possible", i);
        }
        Take(c.script[i]);
        i = i + 1;
      }
      send this, eStep;
    }
    on eStep do {
      var s: seq[tStep];
      s = Possible();
      if (sizeof(s) == 0) { return; }
      Take(s[Pick(sizeof(s))]);
      if (over) { raise halt; }
      if (c.fold) { Fold(); }
      send this, eStep;
    }
  }

  // The steps that are possible now.
  fun Possible(): seq[tStep] {
    var s: seq[tStep];
    if (over) { return s; }
    ChooserSteps();
    LeaderSteps();
    MemberSteps();
    HandoverSteps();
    FollowerSteps();
    ClientSteps();
    ApplicationSteps();
    CallerSteps();
    RepeatedSteps();
    CrashSteps();
    OperatorSteps();
    EndSteps();
    s = todo;
    todo = default(seq[tStep]);
    return s;
  }

  fun Can(what: tDo, node: int, arg: int) { todo += (sizeof(todo), Step(what, node, arg)); }

  fun Take(s: tStep) {
    var n: int; var x: int;
    n = s.node; x = s.arg;
    if (!c.fold) {
      print format("STEP {0} node {1} arg {2} | logs {3} terms {4} | record: term {5}, leaders {6}, markers {7}",
                   s.what, n, x, log, term, recTerm, named, registered);
      if (c.changes > 0) {
        print format("     members {0}, leaders behind {1}, being added {2}, reported {3}", members, behind, joining, reported);
      }
    }
    // The chooser.
    if (s.what == kRaise) { Raise(); }
    else if (s.what == kPromise) { PromiseTerm(n); }
    else if (s.what == kName) { Name(n); }
    // The leader.
    else if (s.what == kPromote) { Promote(n, x); if (!Is(RegisterAfterAck) && !Is(SendBeforeRegister)) { Register(n); } }
    else if (s.what == kPromoteCrash) { Promote(n, x); Restart(n, false); }
    else if (s.what == kPromoteCrashSent) { Promote(n, x); inFlight[MarkerAt(log[n], sizeof(log[n]))] = x; Restart(n, false); }
    else if (s.what == kRegister) { Register(n); }
    else if (s.what == kWrite) { Write(n); }
    else if (s.what == kHearPull) { HearPull(x, n); }
    // A follower.
    else if (s.what == kAdopt) { Adopt(n, x); if (x in values(registered)) { LearnLeader(n, named[x]); } }
    else if (s.what == kPull) { PullFrom(x, n, false); }
    else if (s.what == kPullOne) { PullFrom(x, n, true); }
    else if (s.what == kIngest) { Ingest(x, n); }
    else if (s.what == kPullThrows) { SendSlice(x, n, false); IngestThrows(leads[x], n); }
    else if (s.what == kIngestThrows) { IngestThrows(x, n); }
    else if (s.what == kReport) { Report(n); }
    else if (s.what == kCopy) { FetchCopy(n, x); }
    else if (s.what == kCopyComplete) { FetchTheRest(n); copy[n].complete = true; }
    else if (s.what == kSwap) { SwapIn(n); }
    else if (s.what == kRewind) { Rewind(n, x); }
    else if (s.what == kConfirm) { LearnLeader(n, x); q.confirmed[n] = true; Answer(); }
    // Any node.
    else if (s.what == kVacuum) { Vacuum(n); }
    // The members.
    else if (s.what == kAdd) { NoteJoiner(n, x, false); }
    else if (s.what == kAddRunning) { NoteJoiner(n, x, true); }
    else if (s.what == kChange) { changes = changes + 1; ChangeList(x, n); }
    else if (s.what == kChangeSent) { changes = changes + 1; changing[x] = true; }
    else if (s.what == kChangeLands) { changing -= (n); ChangeList(n, -1); }
    else if (s.what == kReadList) { ReadList(n); }
    else if (s.what == kAskList) { slowReads = slowReads + 1; answers[n] = members; }
    else if (s.what == kUseList) { UseList(n); }
    else if (s.what == kForget) { ForgetJoiner(n, x); }
    else if (s.what == kChangeTwo) { changes = changes + 2; ChangeList(x / 10, n); ChangeList(NodeOf(x), n); }
    // A client.
    else if (s.what == kAsk) { AskQuestion(n, false); }
    else if (s.what == kAskByPlan) { AskQuestion(n, true); }
    else if (s.what == kQuestionArrives) { QuestionArrives(x); }
    else if (s.what == kReturns) { Returns(n); }
    else if (s.what == kSendPlan) { plan = (at = Sent, term = term[n], node = n, by = 0, position = 0, marker = 0); }
    else if (s.what == kPlanArrives) { plan.at = Hanging; plan.by = n; }
    else if (s.what == kPlanLands) { PlanLands(n); }
    // An application.
    else if (s.what == kTake) { TakeBase(n); }
    else if (s.what == kWait) { WaitForBase(n); }
    else if (s.what == kCheckBase) { baseAt = Checked; baseBy = n; }
    else if (s.what == kCommitBase) { CommitBase(n); }
    else if (s.what == kPlanEnds) { PlanEnds(n, x == 1); }
    else if (s.what == kCallerReturns) { CallerReturns(n); }
    // Handing over.
    else if (s.what == kHandBegin) { hands = hands + 1; handing[x] = n; }
    else if (s.what == kHandNotYet) { NotYet(n); }
    else if (s.what == kHandRaise) { RaiseToHandOver(n); }
    else if (s.what == kHandAnswer) { AnswerNotLeading(n); }
    // Messages delivered twice.
    else if (s.what == kKeepPull) { repeats = repeats + 1; pullsAgain[Of(n, x)] = pulls[Of(n, x)]; }
    else if (s.what == kKeepSlice) { repeats = repeats + 1; slicesAgain[Of(n, leads[x])] = Slice(x, sizeof(log[x])); }
    else if (s.what == kKeepCopy) { repeats = repeats + 1; copiesAgain[Of(n, leads[x])] = CopyOf(x); }
    else if (s.what == kPullAgain) { PullAgain(x, n); }
    else if (s.what == kSliceAgain) { SliceAgain(x, n); }
    else if (s.what == kCopyAgain) { CopyAgain(x, n); }
    // Crashes and failures.
    else if (s.what == kRestart) { Restart(n, false); }
    else if (s.what == kPowerCut) { Restart(n, true); }
    else if (s.what == kLoseDisk) { LoseDisk(n); }
    else if (s.what == kWriteThrows) { WriteThrows(n, false); }
    else if (s.what == kPlanThrows) { WriteThrows(n, true); }
    else if (s.what == kResume) { Resume(n, x); }
    else if (s.what == kRegistrationLands) { Reach(RcLanded); registered[0 - x] = inFlight[0 - x]; inFlight -= (0 - x); }
    // The operator.
    else if (s.what == kRecordLost) { RecordLost(n, x == 1); }
    else if (s.what == kStartAgain) { StartAgain(n, x == 1); }
    else if (s.what == kDisksLost) { DisksLost(); }
    else if (s.what == kRankRest) { RankWhatIsLeft(); }
    else if (s.what == kStartControllers) { StartControllers(); }
    else if (s.what == kCheckShows) {
      assert shows[n] >= x,
        format("A6 follower {0} holds committed position {1} but only shows {2}", n, x, shows[n]);
    }
    else if (s.what == kCall) { CallFor(n); }
    else if (s.what == kUndo) { undoing = true; }
    else if (s.what == kDone) { IsDone(); }
    // The failures end.
    else if (s.what == kGoOn) { GoOn(n, false); }
    else if (s.what == kGoOnUnheard) { GoOn(n, true); }
    else if (s.what == kGoIdle) { GoIdle(n); }
    else if (s.what == kGoAlone) { GoAlone(n); }
    else if (s.what == kGoHandOver) { GoHandOver(n, x); }
    // What the text forbids.
    else if (s.what == kReadPosition) { ghost = 1; readBefore[n] = sizeof(log[n]); }
    else if (s.what == kForkedLearns) { Learn(n, Committed(x)); }
    else if (s.what == kResumeAndLead) { ResumeAndGoOn(n); }
    else if (s.what == kOldCopied) { oldMachine[n] = log[x]; }
    else if (s.what == kOldMachine) { OldMachine(n); }
    else if (s.what == kReadLogs) { decided = n + 1; }
    else if (s.what == kOldChooser) { OldChooser(); }
    else if (s.what == kCopyAnswered) { copy[n] = copiesAgain[Of(n, x)]; copiesAgain -= (Of(n, x)); }
    else { RestoreRecord(); }
  }

  fun Is(v: tVariant): bool { return c.variant == v; }

  // Fails the run that denies r, which shows that r can happen.
  fun Reach(r: tReach) { assert c.deny != r, format("{0} happened", r); }

  // =========================================================================
  // The start.
  // =========================================================================

  // Term 1: node 0 leads, its marker is on every node and has been reported. Or
  // the start of failover, with a new record.
  fun Begin() {
    var i: int; var l: seq[int]; var none: seq[int]; var no: seq[seq[int]];
    q = NobodyAsks(); plan.at = NotSent;
    l += (0, -1);
    while (i < c.nodes) { none += (i, 0); i = i + 1; }
    i = 0;
    while (i < c.nodes) {
      log += (i, l); has += (i, true); dropped += (i, 0); vfloor += (i, 0); unclampedDrop += (i, false); term += (i, 1);
      role += (i, Following); leads += (i, 0); tried += (i, 0); reported += (i, none);
      shows += (i, 1); snaps += (i, no); bound += (i, 0); carries += (i, 0); seen += (i, 1);
      i = i + 1;
    }
    if (c.fresh > 0) { StartToUseFailover(); return; }
    role[0] = Leading; leads[0] = 1; tried[0] = 1;
    i = 1;
    while (i < c.nodes) { reported[0][i] = 1; i = i + 1; }
    recTerm = 1; named[1] = 0; registered[-1] = 1; everRegistered += (-1); known = registered; markers = 1;
    top = l; topTerm = 1;
    if (c.idle) { carries[1] = 1; carries[2] = 1; }
    if (LeaderKeepsTrack()) { toldLast[11] = 1; toldLast[12] = 1; }
    if (c.changes > 0) { BeginWithList(); }
  }

  // The first c.members nodes are in the list. Another one has never run, or was a
  // member (c.was).
  fun BeginWithList() {
    var i: int;
    members = FirstList();
    if (c.told) { noted = members; }
    while (i < c.nodes) {
      if (!In(members, i)) {
        stopped[i] = c.was;
        reported[0][i] = 0;
        if (c.was) { pulls[Of(i, 1)] = MyPull(i); } else { Empty(i); shows[i] = -1; seen[i] = -1; }
      }
      i = i + 1;
    }
  }

  fun FirstList(): seq[bool] {
    var i: int; var l: seq[bool];
    while (i < c.nodes) { l += (i, i < c.members); i = i + 1; }
    return l;
  }

  // > [cluster] *Starting a cluster*
  // Initial equal logs (-9 is their initial marker). Marker, 50 and 51 were acknowledged.
  // Empty followers copy from the first leader automatically.
  fun StartToUseFailover() {
    var i: int;
    while (i < 3) {
      log[i] = default(seq[int]);
      log[i] += (0, -9); log[i] += (1, 50);
      if (i != 2 || !Is(StartBehind)) { log[i] += (2, 51); }
      if ((i == 2 && c.fresh == 2) || (i > 0 && Is(StartAlone))) { Empty(i); }
      seen[i] = -1;
      i = i + 1;
    }
    NewRecord(0);
  }

  // > [cluster] "Stop every node and every controller."
  // > [cluster] "Call Node::make_record(store, leader_id, members) to write term 1 with the initial leader, member list, and initial node numbers 1..N."
  // > [cluster] "Start every node with Node::open(dir, options, transport, store)."
  // A pull of an earlier process may still arrive.
  fun NewRecord(leader: int) {
    var n: int; var i: int;
    above = TermBefore();
    gated = c.olds && !Is(LostControllerAtOnce);
    mayStart = false;
    recTerm = above + 1;
    named = default(map[int, int]); named[recTerm] = leader;
    // > [cluster] "Its markers stay"
    if (!c.olds || !(startedAgain && (redone || c.rest)) || Is(LostMarkersDropped)) { registered = default(map[int, int]); }
    everRegistered = default(set[int]); known = registered; inFlight = default(map[int, int]);
    promises = default(map[int, bool]);
    kept = default(map[int, int]);
    if (c.changes > 0) { NewLists(); }
    q = NobodyAsks();
    if (plan.at == Sent) { plan.at = Settled; }   // its session has ended
    top = log[leader]; topTerm = 0;
    if (!c.olds) { acked = Commits(top, sizeof(top)); }   // what the leader held without the store counts
    while (n < c.nodes) {
      if (n + 1 == missed) { n = n + 1; continue; }
      role[n] = Following; leads[n] = 0;
      i = 0;
      while (i < c.nodes) { reported[n][i] = 0; i = i + 1; }
      Open(n, false);
      n = n + 1;
    }
    missed = 0;
  }

  // > [cluster] "first_term must be above every term that the cluster has reached."
  // Where the others are copied before they start, the terms begin at 1 again: messages of the
  // old terms are on their way then, and do no harm.
  fun TermBefore(): int {
    if (!c.olds || Is(LostFirstTermOne)) { return 0; }
    return recTerm;
  }

  // What the new record and its nodes know of the list: `members`, and no other.
  fun NewLists() {
    var n: int;
    earlier = default(seq[bool]);
    changing = default(map[int, bool]); behind = default(map[int, seq[bool]]);
    joining = default(map[int, int]); stopped = default(map[int, bool]);
    while (n < c.nodes) { if (!In(members, n)) { stopped[n] = false; } n = n + 1; }
  }

  // The old leader is not stopped: it runs as before failover, and knows no terms.
  fun StillRuns(n: int): bool { return Is(StartRunning) && n == 0; }

  // =========================================================================
  // > [cluster] *Choosing a leader and externalized liveness*
  // > [cluster] "One stateless external controller owns liveness."
  // =========================================================================

  fun ChooserSteps() {
    var n: int;
    // > [cluster] "Start the controllers only once the chosen leader's marker is committed."
    if (recTerm < above + c.terms && !gated) { Can(kRaise, 0, 0); }
    while (n < c.nodes) {
      // A promise is asked for the term the record holds, while nobody is named.
      if (!StillRuns(n) && !IsAbove(n) && !(recTerm in named) && (In(Voters(), n) || Is(OutsidersPromise))
          && ((term[n] < recTerm && !KeepsTerm(n)) || (has[n] && !(MyPromise(n) in promises)))) {
        Can(kPromise, n, 0);
      }
      if ((!(recTerm in named) || (NamesBlindly() && ghost == 0)) && In(Voters(), n) && CanWin(n)
          && (!c.caller || (IsBest(n) && HasHeard()))) { Can(kName, n, 0); }
      n = n + 1;
    }
  }

  // > [cluster] "Wait for promises from a majority of TermRecord::members for this term"
  fun Voters(): seq[bool] {
    if (Is(ElectOnFirstList)) { return FirstList(); }
    return members;
  }

  // > [cluster] "Raise the term in TermStore (term + 1, empty leader). Do not raise a term that already has no leader"
  // > [cluster] "reports for lower terms are never used"
  // Not raising a leaderless term saves time; here anybody may raise at any moment.
  fun Raise() {
    recTerm = recTerm + 1;
    if (!Is(ChangeUnfenced)) { changing = default(map[int, bool]); }
    known = registered;
    inFlight = default(map[int, int]);   // its compare-and-swap fails from now on
    if (!Is(OldReports)) { promises = default(map[int, bool]); }
  }

  // > [cluster] "A node adopts term first, and only then reads its position, markers, and local health"
  // > [cluster] "only nodes with data count"
  // A node that already promised may be asked again, by a chooser that took over.
  fun PromiseTerm(n: int) {
    if (IsAbove(n)) { return; }
    if (has[n]) { promises[MyPromise(n)] = true; }
    if (Is(PromiseAcrossSwap)) { readBefore -= (n); }
    if (term[n] < recTerm && !KeepsTerm(n)) { Adopt(n, recTerm); }
  }

  // > [cluster] "No record, or one with a lower term than the node has met, is taken as a store that is away."
  // So such a node answers nobody. Only one that the operator missed can be there.
  fun IsAbove(n: int): bool { return c.olds && term[n] > recTerm; }

  // The variants in which a promise leaves the node where it was.
  fun KeepsTerm(n: int): bool {
    return Is(ReportWithoutPromise) || (Is(LeaderKeepsLeading) && role[n] == Leading);
  }

  fun MyPromise(n: int): int {
    if (Is(ReportShown)) { return Of(n, Rank(First(log[n], Max(shows[n], 0)))); }
    if (Is(RankTermOnly)) { return Of(n, Rank(log[n]) / 100 * 100); }
    if (Is(PromiseAcrossSwap) && n in readBefore) { return Of(n, Rank(log[n]) / 100 * 100 + readBefore[n]); }
    return Of(n, Rank(log[n]));
  }

  // > [cluster] *Which log is the best*: "Take the newest of the node's markers that TermRecord::markers holds. Its
  // > term comes first, and then the sequence up to which the log counts."
  // > [cluster] "The log counts up to the next marker after that one, without it, or to its end if there is none."
  // > [cluster] "and such logs rank the same."
  // Unregistered ones below it cut nothing: its leader had them in its log too. One number:
  // the term * 100 and the sequence. If the record holds none of the markers, the log counts
  // up to the first of them.
  fun Rank(l: seq[int]): int {
    var i: int; var p: int;
    p = sizeof(l);
    if (Is(LongestLogWins)) { return p; }
    i = p - 1;
    while (i >= 0) {
      if (l[i] < 0) {
        if (Is(MarkersOrderLeaders)) { return (50 + l[i]) * 100 + p; }
        if (l[i] in known) { if (Is(AnyUnknownCuts)) { p = Min(p, FirstUnknown(l)); } return known[l[i]] * 100 + p; }
        if (Is(UnknownMarkerLowest)) { return p; }
        if (Is(UnknownMarkerHighest)) { return 9000 + p; }
        if (Is(RankFromMarker)) { p = i + 1; }
        else if (!Is(UnknownMarkerExtends) && !Is(BlindAndExtends)) { p = i; }
      }
      i = i - 1;
    }
    return p;
  }

  // > [cluster] *The term record*: "Once the leader of term T knows that its own registered marker M_T is held by a majority of members"
  // > [cluster] "removes all but the newest 32 entries from markers"
  // Here c.recent of those with term < leads[x] are left, which is 0 in most rows: the more is
  // pruned, the more an election has to do without. Once committed on a majority, and while no
  // membership change is in flight.
  fun PruneMarkers(x: int, p: int) {
    var m: int;
    var keptM: map[int, int];
    if (leads[x] != recTerm || role[x] != Leading || x in behind || Waits(x) || sizeof(changing) > 0) { return; }
    if (p < LastMarkerPosition(log[x])) { return; }
    foreach (m in keys(registered)) {
      if (registered[m] >= leads[x] || (!Is(PruneAllOlder) && NewerThan(registered[m], leads[x]) < c.recent)) { keptM[m] = registered[m]; }
    }
    registered = keptM;
  }

  // How many terms between these two have a marker in the record.
  fun NewerThan(t: int, last: int): int {
    var o: int; var r: int;
    foreach (o in values(registered)) { if (o > t && o < last) { r = r + 1; } }
    return r;
  }

  // How many entries are below the first marker that the record does not hold.
  fun FirstUnknown(l: seq[int]): int {
    var i: int;
    while (i < sizeof(l) && (l[i] > 0 || l[i] in everRegistered)) { i = i + 1; }
    return i;
  }

  // > [cluster] "Name one node that ranks at least as high as a majority"
  // > [cluster] "those that promised and do not rank higher than it (itself counted) must form a majority of members."
  // More may have promised, and rank higher. Which of these nodes is taken saves time, so
  // here any may be.
  fun CanWin(n: int): bool {
    var p: int; var o: int;
    foreach (p in keys(promises)) {
      if (NodeOf(p) == n) {
        if (Is(OnePromise)) { return true; }
        if (Is(AnyPromised) && sizeof(NoneBetter(n, 9999)) + 1 >= MajorityOf(Voters())) { return true; }
        if (Is(SickLeftOut)) {
          if (n in hidden) { return false; }
          foreach (o in keys(promises)) { if (NodeOf(o) in hidden) { return true; } }
        }
        if (sizeof(NoneBetter(n, RankOf(p))) + 1 >= MajorityOf(Voters())) { return true; }
      }
    }
    return false;
  }

  // > [cluster] "Of those, name the one that ranks highest"
  // With c.caller only: no rule for committed writes needs it.
  fun IsBest(n: int): bool {
    var p: int; var o: int; var best: int;
    if (Is(NameAnyEligible)) { return true; }
    foreach (o in keys(promises)) { best = Max(best, RankOf(o)); }
    foreach (p in keys(promises)) { if (NodeOf(p) == n && RankOf(p) == best) { return true; } }
    return false;
  }

  // > [cluster] "Once a majority has promised, wait up to promise_wait for the other members to promise too."
  // With c.heard: only the last leader does not answer, so the wait ends when all others have.
  fun HasHeard(): bool {
    var n: int;
    if (!c.heard || Is(NameAtMajority)) { return true; }
    while (n < c.nodes) {
      if (!(recTerm - 1 in named && named[recTerm - 1] == n) && !HasPromised(n)) { return false; }
      n = n + 1;
    }
    return true;
  }

  fun HasPromised(n: int): bool {
    var p: int;
    foreach (p in keys(promises)) { if (NodeOf(p) == n) { return true; } }
    return false;
  }

  // The nodes but n that have promised with this rank or a lower one.
  fun NoneBetter(n: int, rank: int): set[int] {
    var o: int; var r: set[int];
    foreach (o in keys(promises)) { if (NodeOf(o) != n && RankOf(o) <= rank) { r += (NodeOf(o)); } }
    return r;
  }

  // Whether node n is in a list, and how many of its nodes are a majority.
  fun In(l: seq[bool], n: int): bool { return sizeof(l) == 0 || l[n]; }

  fun MajorityOf(l: seq[bool]): int {
    var m: bool; var k: int;
    if (sizeof(l) == 0) { return c.nodes / 2 + 1; }
    foreach (m in l) { if (m) { k = k + 1; } }
    return k / 2 + 1;
  }

  // > [cluster] "term has no leader"
  fun Name(n: int) {
    if (recTerm in named) { ghost = -1; }
    if (c.deny == RcNamedBelow) { LookNamedBelow(n); }
    if (sizeof(called) > 0) { LookAtCalled(n); }
    named[recTerm] = n;
    if (!NamesBlindly() && !Is(OldReports)) { promises = default(map[int, bool]); }
    if (ghost == n * 2 + 1) { Reach(RcCopiedVotes); }
  }

  // Everybody has promised once.
  fun LookNamedBelow(n: int) {
    var o: int; var p: int;
    foreach (p in keys(promises)) {
      if (NodeOf(p) == n) { foreach (o in keys(promises)) { if (RankOf(o) > RankOf(p)) { Reach(RcNamedBelow); } } }
    }
  }

  fun NamesBlindly(): bool {
    return Is(NameBlindly) || Is(RegisterTwice) || Is(BlindAndExtends);
  }

  // =========================================================================
  // > [cluster] *Becoming the leader* *When a commit counts*
  // =========================================================================

  fun LeaderSteps() {
    var n: int; var t: int; var x: int; var k: int;
    while (n < c.nodes) {
      if (StillRuns(n) && writes < c.writes) { Can(kWrite, n, 0); }
      foreach (t in keys(named)) {
        if (!StillRuns(n) && MayPromote(n, t)) {
          Can(kPromote, n, t);
          // > [cluster] "A leader writes its marker before it can register it, so a crash between the two leaves an unregistered marker."
          if (restarts < c.restarts && t == recTerm) {
            Can(kPromoteCrash, n, t);
            if (c.lands) { Can(kPromoteCrashSent, n, t); }
          }
        }
      }
      if (role[n] == Promoting && (!Is(RegisterAfterAck) || Reaches(n) >= LastMarkerPosition(log[n]))) {
        Can(kRegister, n, 0);
      }
      if (Serves(n) && TakesPlans(n) && !(n in hidden) && writes < c.writes) { Can(kWrite, n, 0); }
      if (vacuums < c.vacuums && has[n] && CanVacuum(n)) { Can(kVacuum, n, 0); }
      if (Is(ResumeAndLead) && role[n] == Leading && ghost == 0) { Can(kResumeAndLead, n, 0); }
      n = n + 1;
    }
    foreach (k in keys(pulls)) {
      x = LeaderOf(TermOf(k));
      if (x >= 0 && (role[x] == Leading || Is(RegisterAfterAck))) { Can(kHearPull, NodeOf(k), TermOf(k)); }
    }
  }

  // > [cluster] "Read the record again: the term is this one, this node is named, and there is no marker for this term. The node has data, and its engine is not degraded."
  // > [cluster] "Every plan that it took in an earlier term has ended"
  // > [cluster] "or a write that hung could still be made after a read has shown that it never was."
  // The record may have moved on since the node read it. A node that raised the term to
  // hand over and answered NotLeading does not lead in that term.
  fun MayPromote(n: int, t: int): bool {
    return named[t] == n && t >= term[n] && tried[n] < t && role[n] == Following && (!HasQuit(n, t) || Is(HandoverLeadsAgain))
        && (has[n] || Is(EmptyNodeLeads)) && !(n in hidden) && (!HasTaken(n) || Is(PlanOutlivesTerm))
        && (!(t in values(registered)) || NamesBlindly() || c.lands);
  }

  // > [cluster] "set_mode(Mode::Leader). The engine appends its marker at durable_sequence() + 1 and syncs it."
  // > [cluster] "before leading, ingesting, or resuming."
  // A copy is given up before the node leads. Registering follows at once: nothing else can
  // see the node in between, but for a crash, which is a step of its own.
  fun Promote(x: int, t: int) {
    if (term[x] < t) { term[x] = t; RefuseSlices(x); }
    tried[x] = t;
    has[x] = true;
    if (!Is(CopyKeptOnLead)) { GiveUpCopy(x); }
    AppendMarker(x);
    role[x] = Promoting;
    leads[x] = t;
    if (!Is(NoMarkerSnapshot)) { Snapshot(x); }
    if (Is(ReadLiveState)) { Show(x, log[x]); }
  }

  fun AppendMarker(x: int) {
    markers = markers + 1;
    log[x] += (sizeof(log[x]), -markers);
  }

  // > [cluster] "Register the marker via compare-and-swap. Only then does the node lead. If the record has moved on, the node steps down."
  // > [cluster] "A leader reads the record every poll_interval, when it registers its marker, and before and after each membership change. It adopts the list it finds."
  // It is not in `behind` now.
  fun Register(x: int) {
    var t: int;
    t = leads[x];
    if (Is(RecogniseAny) && t == recTerm && t in values(registered)) { role[x] = Leading; return; }
    if ((t != recTerm && !Is(RegisterUnfenced)) || (t in values(registered) && !Is(RegisterTwice))) {
      StepDown(x);
      return;
    }
    if (Is(MarkersPruned)) { registered = default(map[int, int]); }
    assert !HasQuit(x, t), "A7 it has answered NotLeading, and leads";
    registered[MarkerAt(log[x], sizeof(log[x]))] = t;
    everRegistered += (MarkerAt(log[x], sizeof(log[x])));
    inFlight = default(map[int, int]);
    role[x] = Leading;
    if (t >= topTerm) {
      assert IsPrefix(called, log[x]),
        format("C1 Ack::Caller acknowledged {0}, the leader of term {1} has {2}", called, t, log[x]);
      assert IsPrefix(acked, log[x]),
        format("A1 acknowledged {0}, the leader of term {1} has {2}", acked, t, log[x]);
      assert IsPrefix(shown, log[x]),
        format("A2 shown {0}, the leader of term {1} has {2}", shown, t, log[x]);
      LeadsAfterHandover(x, t);
      LookAtBase(log[x], true);
      top = log[x];
      topTerm = t;
      if (c.deny == RcHungLeadsAgain && ghost == x + 1) { Reach(RcHungLeadsAgain); }
    }
    if (Alone(x)) { Acknowledge(x, sizeof(log[x])); }
  }

  // > [cluster] "Until the marker is registered, the node sends no slice, takes no plan, and answers no question."
  fun Serves(x: int): bool {
    return role[x] == Leading
        || (role[x] == Promoting && (Is(SendBeforeRegister) || Is(RegisterAfterAck)));
  }

  // The node that leads term t in its own mind, -1 for none.
  fun LeaderOf(t: int): int {
    var x: int;
    while (x < c.nodes) {
      if (role[x] != Following && leads[x] == t) { return x; }
      x = x + 1;
    }
    return -1;
  }

  // A plan that the leader accepts, or any write of its own.
  fun Write(x: int) {
    writes = writes + 1;
    log[x] += (sizeof(log[x]), writes);
    TookPlan(x);
    Snapshot(x);
    if (Is(AckAlone) || StillRuns(x) || Alone(x)) { Acknowledge(x, sizeof(log[x])); }
    if (Is(ReadLiveState)) { Show(x, log[x]); }
  }

  // > [cluster] "A refused pull is never counted as a report for commits or vacuum."
  // The leader compares the pull with its own log; refuses a node outside its list, and one
  // that is being added below the end of its copy.
  fun HearPull(t: int, n: int) {
    var m: tPull;
    m = pulls[Of(n, t)];
    pulls -= (Of(n, t));
    Reports(LeaderOf(t), n, t, m);
  }

  fun Reports(x: int, n: int, t: int, m: tPull) {
    if (c.changes > 0 && !Served(x, n, m.pos)) {
      if (Of(n, x) in joining && joining[Of(n, x)] > 0) { Reach(RcBelowCopy); }
      return;
    }
    if (Is(MovedWhileWaiting)) { toldLast[Of(n, t)] = Committed(x); }
    if ((m.pos > sizeof(log[x]) || MarkerAt(log[x], m.pos) != m.marker) && !Is(CountRefused)) { return; }
    // > [cluster] "A pull below what the same member has already reported in this term is refused, and the node copies again."
    if (!Is(LowerPullCounts)) { m.pos = Max(reported[x][n], m.pos); }
    reported[x][n] = m.pos;
    if (x in kept && Reaches(x) >= kept[x]) { kept -= (x); }
    if (Is(LostSettledList)) { LookSettled(x); }
    if (Committed(x) > 0) { Acknowledge(x, Min(Committed(x), sizeof(log[x]))); }
  }

  // The furthest position that a majority has reached, the leader x included.
  // > [cluster] "Commits and confirmations are counted on the leader's list only."
  fun Reaches(x: int): int {
    var l: seq[bool]; var i: int; var o: int; var p: int;
    var need: int; var have: int; var far: int;
    l = ListOf(x);
    need = MajorityOf(l);
    if (need == 1) { return sizeof(log[x]); }
    while (i < c.nodes) {
      p = reported[x][i];
      if (p > far && (In(l, i) || CountsOutside(x, i))) {
        have = 1; o = 0;
        while (o < c.nodes) {
          if (reported[x][o] >= p && (In(l, o) || CountsOutside(x, o))) { have = have + 1; }
          o = o + 1;
        }
        if (have >= need) { far = p; }
      }
      i = i + 1;
    }
    return far;
  }

  // > [cluster] "A commit is acknowledged once a majority of members holds it (the leader included), and that majority also holds the leader's own marker."
  // > [cluster] "A committed position never goes back. If a majority of a new list has reached less, it waits where it is."
  // 0 until the leader's own marker is held by a majority.
  fun Committed(x: int): int {
    var p: int;
    if (role[x] == Following) { return 0; }
    if (x in kept) { return kept[x]; }
    p = Reaches(x);
    if (p >= LastMarkerPosition(log[x]) || Is(AckBeforeOwnMarker)) { return p; }
    return 0;
  }

  // Everything of x's log up to p is committed: commit() may return Committed.
  fun Acknowledge(x: int, p: int) {
    var l: seq[int];
    l = Commits(log[x], p);
    assert OneLine(acked, l),
      format("A1 acknowledged {0}, now {1} in term {2}", acked, l, leads[x]);
    assert OneLine(shown, l),
      format("A2 shown {0}, acknowledged {1} in term {2}", shown, l, leads[x]);
    if (leads[x] < topTerm) {
      assert IsPrefix(l, top),
        format("A1 term {0} acknowledged {1}, the leader of term {2} has {3}", leads[x], l, topTerm, top);
    }
    if (sizeof(l) > sizeof(acked)) {
      if (leads[x] < recTerm && recTerm in named) { Reach(RcLateAck); }
      if (leads[x] >= 3) { Reach(RcThirdTerm); }
      if (startedAgain && leads[x] >= 2) { Reach(RcAgainLed); }
      if (startedAgain && c.olds && leads[x] > above + 1) { Reach(RcRecoverLed); }
      if (openedAgain) { Reach(RcCopyCounted); }
      if (sizeof(l) < LastMarkerPosition(log[x])) { Reach(RcOldEntryAcked); }
      if (c.deny == RcUnknownBelow && FirstUnknown(log[x]) < sizeof(log[x])) { Reach(RcUnknownBelow); }
      if (c.changes > 0) { LookAtLists(x); }
      LookAtBase(l, false);
      acked = l;
      Conclusive(l);
    }
    if (gated && leads[x] == recTerm && named[recTerm] == x) { mayStart = true; }
    PruneMarkers(x, p);
    if (c.reads) { Learn(x, p); }
    Answer();
  }

  // Adopting a higher term, a crash, or an engine that failed.
  // > [cluster] "and sends no acknowledgement, slice or answer of the old term afterwards."
  fun StepDown(x: int) {
    var k: int; var i: int;
    if (role[x] == Following) { return; }
    foreach (k in keys(pulls)) { if (TermOf(k) == leads[x]) { pulls -= (k); } }
    if (q.at == AtLeader && q.leader == x) { Unanswered(); }
    role[x] = Following;
    leads[x] = 0;
    behind -= (x);
    kept -= (x);
    handing -= (x);
    answers -= (x);
    foreach (k in keys(joining)) { if (TermOf(k) == x) { joining -= (k); } }
    if (Is(ReportsKept)) { return; }
    while (i < c.nodes) { reported[x][i] = 0; i = i + 1; }
  }

  // > [cluster] "A waiting PULL is answered as soon as there are new entries, or committed > last_committed, or vacuum_bound > last_vacuum_bound, or after poll_interval."
  // Safety must not rest on when an answer comes, so without c.idle every answer that shows
  // something may.
  fun HasNews(x: int, n: int): bool {
    if (sizeof(log[x]) > sizeof(log[n])) { return true; }
    if (Is(PullWaitsForEntries)) { return false; }
    if (c.vacuums > 0 && RetainAfter(x) > bound[n] && !Is(BoundUntold)) { return true; }
    if (!c.reads) { return false; }
    if (!c.idle) { return CanLearn(n, Committed(x)); }
    if (LeaderKeepsTrack()) {
      if (!(Of(n, leads[x]) in toldLast)) { return Committed(x) > 0; }
      return Committed(x) > toldLast[Of(n, leads[x])];
    }
    return Committed(x) > carries[n];
  }

  fun LeaderKeepsTrack(): bool { return Is(ToldOnce) || Is(MovedWhileWaiting); }

  // =========================================================================
  // > [cluster] *Adding and removing members*
  // =========================================================================

  // > [cluster] "The leader changes it one node at a time."
  // Only the leader of the record's term can: the compare-and-swap of another one fails, and
  // it steps down.
  fun MemberSteps() {
    var x: int; var n: int; var o: int; var k: int;
    if (c.changes == 0) { return; }
    while (x < c.nodes) {
      if (x in answers) { Can(kUseList, x, 0); }
      if (role[x] == Leading && leads[x] == recTerm && !(x in hidden)) {
        if (slowReads < c.slow && !(x in answers)) { Can(kAskList, x, 0); }
        if (x in behind && !Is(OldListForEver) && !Waits(x)) { Can(kReadList, x, 0); }
        n = 0;
        while (n < c.nodes) {
          if (MayChange(x, n)) {
            // With c.unsure in three steps, the last of which may never come.
            if (!c.unsure) { Can(kChange, x, n); } else if (!(n in changing)) { Can(kChangeSent, x, n); }
            o = 0;
            while (Is(TwoAtOnce) && o < n) {
              if (MayChange(x, o) && changes + 1 < c.changes) { Can(kChangeTwo, x, Of(o, n)); }
              o = o + 1;
            }
          }
          if (n != x && changes < c.changes && !In(ListOf(x), n) && !(Of(n, x) in joining) && !(n in hidden)
              && Wants(n)) {
            Can(kAdd, n, x);
            if (c.running && n in stopped && stopped[n]) { Can(kAddRunning, n, x); }
          }
          if (Of(n, x) in joining && MayForget(x, n)) { Can(kForget, n, x); }
          n = n + 1;
        }
      }
      x = x + 1;
    }
    foreach (k in keys(changing)) { Can(kChangeLands, k, 0); }
  }

  // > [cluster] *The term record*: "caller is leader, markers[term] is registered"
  // > [cluster] "adds one member" "or removes one that is not the leader"
  // A leader that is behind has not read the record, and its swap would fail.
  fun MayChange(x: int, n: int): bool {
    // > [cluster] "Add and remove members when it is done, and the node that step 4 holds back has been emptied."
    if (gated || changes >= c.changes || !Holds(x, n) || !Wants(n)) { return false; }
    if (Waits(x)) { return false; }
    if (Is(OldListForEver)) { return n != x && (In(members, n) || Ready(x, n)); }
    if (x in behind) { return false; }
    // The second condition is for the rows that look at what it is for. The others hold
    // without it, so nothing safe rests on it.
    if (c.gone && !HoldsNext(x, n)) { return false; }
    if (In(members, n)) { return n != x || Is(LeaderRemovesItself); }
    return Ready(x, n);
  }

  // > [cluster] "The leader changes the list only when a majority of the present one holds its own marker and everything up to its committed position."
  fun MayCount(x: int): bool {
    if (!Is(ChangeBeforeAcked) && x in kept) { return false; }
    return Is(ChangeBeforeMarker) || Reaches(x) >= LastMarkerPosition(log[x]);
  }

  // The rule for this change. ChangeByNextList: of the next list, those without the marker or
  // without something acknowledged are too few for a majority.
  fun Holds(x: int, n: int): bool {
    var i: int; var need: int; var without: int; var next: seq[bool];
    if (!Is(ChangeByNextList)) { return MayCount(x); }
    next = ListOf(x);
    next[n] = !next[n];
    need = Max(Committed(x), LastMarkerPosition(log[x]));
    while (i < c.nodes) {
      if (next[i] && i != x && reported[x][i] < need) { without = without + 1; }
      i = i + 1;
    }
    return without < MajorityOf(next);
  }

  // > [cluster] "A second condition preserves liveness: a majority of the next list holds the same"
  // Counted when the change is made: a call may have waited for the first condition, or for
  // the node that is added, and more may be committed by then. NextAtCall counts what was
  // committed when the call was made, and that was no more than the marker.
  fun HoldsNext(x: int, n: int): bool {
    var i: int; var have: int; var need: int; var next: seq[bool];
    if (Is(ChangeByNextList) || Is(WithoutNext)) { return true; }
    next = ListOf(x);
    next[n] = !next[n];
    need = LastMarkerPosition(log[x]);
    if (!Is(NextAtCall)) { need = Max(need, Committed(x)); }
    while (i < c.nodes) {
      if (next[i] && (i == x || reported[x][i] >= need)) { have = have + 1; }
      i = i + 1;
    }
    return have >= MajorityOf(next);
  }

  // What the leader could tell the operator after a change.
  fun LookSettled(x: int) {
    if (leads[x] == recTerm && !(x in behind) && MayCount(x)) { settled = true; }
  }

  // The node n has its copy and follows.
  // > [cluster] "Once it is close (a pull arriving after the copy is at or past the leader's head at the previous pull)"
  // That saves time, and nothing safe rests on it.
  fun Ready(x: int, n: int): bool {
    var k: int;
    k = Of(n, x);
    if (!(k in joining)) { return false; }
    return Is(AddedWithoutData) || (joining[k] > 0 && reported[x][n] >= joining[k]);
  }

  // > [cluster] "The leader notes that the node is being added"
  // A removed node can be added again, running or not: it goes on with what it has in
  // memory, its copy too, or begins as a new process. One that goes on, or that another
  // leader was adding, finds the term in the record.
  fun NoteJoiner(n: int, x: int, running: bool) {
    joining[Of(n, x)] = 0;
    if (n in stopped) {
      stopped -= (n);
      if (!running) { StepDown(n); Open(n, false); return; }
      if (c.deny == RcAddedRunning) { ghost = n + 1; }
    }
    if (term[n] < recTerm) { Adopt(n, recTerm); }
  }

  // > [cluster] "If the node is being added, stop starting any new add swap, settle any open swap first, and if it landed as a member, remove it."
  // > [cluster] "Only when no swap is open and a subsequent read shows the node is not a member does the leader forget its position and copy state."
  // A swap that is open and settles makes it a member here, unless the term is raised. The
  // process of that node may go on.
  fun MayForget(x: int, n: int): bool {
    if (c.told && (sizeof(wanted) == 0 || AskedFor()[n])) { return false; }
    if (!c.told && forgets >= c.forgets) { return false; }
    return Is(ForgetsAtOnce) || (sizeof(changing) == 0 && !(x in behind));
  }

  fun ForgetJoiner(n: int, x: int) {
    if (!c.told) { forgets = forgets + 1; }
    joining -= (Of(n, x));
    reported[x][n] = 0;
  }

  // The swap on the record: n is added or removed. `by` is the leader that knows of it, -1
  // if the answer is lost.
  // > [cluster] "Execute the Change CAS on the read version"
  // > [cluster] "After Swapped::Unknown the caller sends the same swap again until the answer is Yes or No"
  // > [cluster] "One of them has settled it then, and a late copy does nothing."
  // The change lands once, at any moment, if the term allows. The other three changes go by
  // the same rule. A raise or a naming that lands late is that step taken later. A
  // registration that does is kRegistrationLands.
  fun ChangeList(n: int, by: int) {
    var y: int; var was: int; var old: seq[bool];
    if (Is(OldListForEver)) { by = -1; }
    if (by >= 0) { was = Committed(by); }
    old = members;
    earlier = old;
    settled = false;
    members[n] = !members[n];
    if (!members[n]) { stopped[n] = true; }
    if (c.deny == RcAddedRunning && members[n] && ghost == n + 1) { Reach(RcAddedRunning); }
    if (!Is(ChangeUnfenced)) { changing = default(map[int, bool]); }
    while (y < c.nodes) {
      if (role[y] == Leading && y != by && !(y in behind)) { behind[y] = old; }
      if (y in behind && behind[y] == members) { behind -= (y); }
      y = y + 1;
    }
    if (by >= 0) { TakeList(by, was); }
  }

  // > [cluster] "A leader reads the record every poll_interval, when it registers its marker, and before and after each membership change. It adopts the list it finds."
  // It may at any moment, or never.
  fun ReadList(x: int) {
    var was: int;
    was = Committed(x);
    behind -= (x);
    TakeList(x, was);
  }

  // > [cluster] "It has one call to the record at a time, and uses the answer before making the next."
  fun Waits(x: int): bool { return x in answers && !Is(OldAnswerUsed); }

  // The same where the answer is late: the record may have another list by now.
  // > [cluster] "It has one call to the record at a time, and uses the answer before making the next. The answer of a call that timed out or was abandoned is never used, or an old answer could move the leader back by more than one member list."
  fun UseList(x: int) {
    var was: int; var l: seq[bool]; var n: int; var differ: int;
    was = Committed(x);
    l = answers[x];
    while (n < c.nodes) { if (l[n] != members[n]) { differ = differ + 1; } n = n + 1; }
    assert differ < 2 || leads[x] < recTerm || Is(OldAnswerUsed), "the leader is two changes behind";
    answers -= (x);
    if (l == members) { behind -= (x); } else { Reach(RcOldAnswer); behind[x] = l; }
    TakeList(x, was);
  }

  // x goes by another list from now on, and had committed `was` before.
  fun TakeList(x: int, was: int) {
    var n: int; var l: seq[bool];
    l = ListOf(x);
    while (n < c.nodes) {
      if (l[n]) { joining -= (Of(n, x)); }
      else if (!(Of(n, x) in joining) && !Is(RemovedCounted)) { reported[x][n] = 0; }
      n = n + 1;
    }
    kept -= (x);
    if (Reaches(x) < was && !Is(CommittedGoesBack)) { Reach(RcCommittedWaits); kept[x] = was; }
    if (Is(LostSettledList)) { LookSettled(x); }
    // A shorter list may have reached more.
    if (Committed(x) > 0) { Acknowledge(x, Min(Committed(x), sizeof(log[x]))); }
  }

  // The list that x counts on: at most one membership change behind.
  fun ListOf(x: int): seq[bool] {
    if (x in behind) { return behind[x]; }
    return members;
  }

  // x is the only member in its list: what it writes is committed.
  fun Alone(x: int): bool { return c.changes > 0 && MajorityOf(ListOf(x)) == 1; }

  // Whether x serves n, which is at this position, and takes its pull for a report.
  // > [cluster] "The leader refuses its pulls until it has served that copy, and refuses any pull below the end of that copy."
  // Here a copy is noted when it begins.
  fun Served(x: int, n: int, position: int): bool {
    var k: int;
    k = Of(n, x);
    if (In(ListOf(x), n) || Is(RemovedServed) || Is(RemovedCounted)) { return true; }
    if (!(k in joining)) { return false; }
    if (Is(JoinerKeepsDirectory)) { return true; }
    return joining[k] > 0 && (position >= joining[k] || Is(JoinerBelowCopy));
  }

  // The variants that count nodes outside the list for commits.
  fun CountsOutside(x: int, n: int): bool {
    return (Is(JoinerCounted) && Of(n, x) in joining) || (Is(RemovedCounted) && n in stopped);
  }

  // Whether n runs the protocol: it is a member, or was started to be added. One that was
  // removed goes on with a leader that still counts it, and does nothing else.
  fun Runs(n: int): bool { return !(n in stopped); }

  // For the reach rows only: x acknowledges.
  fun LookAtLists(x: int) {
    var y: int; var n: int; var l: seq[bool];
    l = ListOf(x);
    if (x in behind) { Reach(RcBehindAck); }
    if (MajorityOf(l) == 1) { Reach(RcAlone); }
    if (c.deny == RcBehindReplaced && x in behind) { ghost = leads[x]; }
    if (c.deny == RcBehindReplaced && ghost > 0 && leads[x] > ghost) { Reach(RcBehindReplaced); }
    while (y < c.nodes) {
      if (y != x && role[y] == Leading && ListOf(y) != l) { Reach(RcOverlappingLists); }
      if (!In(FirstList(), y) && In(l, y) && y != x && MajorityOf(l) > 1) {
        n = reported[x][y];
        reported[x][y] = 0;
        if (Reaches(x) <= sizeof(acked)) { Reach(RcJoinerNeeded); if (c.was) { Reach(RcAddedAgain); } }
        reported[x][y] = n;
      }
      y = y + 1;
    }
  }

  // =========================================================================
  // > [cluster] *Choosing a leader and externalized liveness*: "Graceful handover (hand_over)."
  // Models the drain-before-raise and commit-to-target safety invariants (leader-driven in
  // this model; controller-driven via DRAIN_FOR_HANDOVER in the design). Any node ranking as
  // high as a majority may be named, the old leader too.
  // =========================================================================

  fun HandoverSteps() {
    var x: int; var n: int;
    if (c.hands == 0) { return; }
    while (x < c.nodes) {
      if (role[x] == Leading && !(x in handing) && leads[x] == recTerm && !(x in hidden) && hands < c.hands) {
        n = 0;
        while (n < c.nodes) { if (n != x && In(ListOf(x), n)) { Can(kHandBegin, n, x); } n = n + 1; }
      }
      if (x in handing) {
        Can(kHandNotYet, x, 0);
        if (leads[x] == recTerm && recTerm < c.terms && MayRaise(x)) { Can(kHandRaise, x, 0); }
      }
      if (c.quits && MayQuit(x)) { Can(kHandAnswer, x, 0); }
      x = x + 1;
    }
  }

  // > [cluster] "immediately refuses new plans with NotApplied"
  fun TakesPlans(x: int): bool { return !(x in handing) || Is(HandoverTakesPlans); }

  // > [cluster] "waits until every in-flight plan is answered, its whole log is committed, and target has reported the leader's own position"
  // A plan in the log is answered as soon as it is committed. HasTaken: one that was taken
  // and is not in the log yet. It has to end: an Unknown from a deadline is no answer here.
  fun MayRaise(x: int): bool {
    if (Is(HandoverEarly)) { return true; }
    if (HasTaken(x) && !Is(HandoverTakenLate)) { return false; }
    if (reported[x][handing[x]] < sizeof(log[x])) { return false; }
    if (Committed(x) < sizeof(log[x]) && !Is(HandoverUncommitted)) { return false; }
    // > [cluster] "The leader verifies target is in TermRecord::members (refusing otherwise, and aborting/refusing if target is removed mid-drain)"
    if (In(members, handing[x]) || Is(HandoverToRemoved)) { return true; }
    Reach(RcHandedAway);
    return false;
  }

  // > [cluster] "The leader stays drained until the term advances or its local drain_ttl timer expires (so if the controller crashes mid-handover, the leader resumes accepting plans instead of staying wedged)."
  // Once it resumes taking plans, a later raise is a failover like any other: what it takes
  // from now on may be lost.
  fun NotYet(x: int) {
    handing -= (x);
    if (c.deny == RcHandedLater) { ghost = 1; }
  }

  // > [cluster] "runs Raise -> PROMISE (waiting for target's promise) -> Name(target)."
  // The chosen node ranks as high as any unless it lost its disk since. The leader steps
  // down when it promises or hears of the next one. Until then its raise may be on its way.
  fun RaiseToHandOver(x: int) {
    var i: int; var n: int;
    n = handing[x];
    handedTerm = leads[x];
    handedTo = n;
    handed = log[x];
    if (ghost == 2) { Reach(RcHandedLater); }
    saidNotLeading = false;
    Raise();
    while (i < c.nodes) {
      assert !has[i] || !has[n] || !In(members, i) || !In(members, n) || Rank(log[i]) <= Rank(log[n]),
        "A7 the chosen node does not even tie";
      i = i + 1;
    }
  }

  // The timeout comes after the raise, and nobody is named yet: NotYet when the record names
  // this node, otherwise NotLeading. It has met the higher term.
  fun MayQuit(x: int): bool {
    return handedTerm > 0 && recTerm == handedTerm + 1 && named[handedTerm] == x && !(recTerm in named)
        && !saidNotLeading;
  }

  fun AnswerNotLeading(x: int) {
    saidNotLeading = true;
    if (term[x] < recTerm) { Adopt(x, recTerm); }
  }

  // If the draining old leader is named again in the handover term, it does not promote.
  fun HasQuit(n: int, t: int): bool {
    return saidNotLeading && t == handedTerm + 1 && named[handedTerm] == n;
  }

  // The leader x has taken a plan. While it hands over it should not have.
  fun TookPlan(x: int) {
    if (x in handing && handedTerm > 0 && leads[x] == handedTerm) { handed = log[x]; }
    if (x in handing) { Reach(RcTakenBefore); }
    if (c.deny == RcHandedLater && ghost == 1) { ghost = 2; }
    if (!(x in handing) && handedTerm > 0 && leads[x] == handedTerm) { Reach(RcTakenAfter); }
  }

  // > [cluster] "Because the old leader's full log is committed and on target, nothing is lost, no write becomes Unknown, and the old leader rejoins as a follower without needing a full DB copy."
  fun LeadsAfterHandover(x: int, t: int) {
    if (handedTerm == 0 || t <= handedTerm) { return; }
    assert IsPrefix(handed, log[x]),
      format("A7 the leader that handed over had {0}, the leader of term {1} has {2}", handed, t, log[x]);
    if (t == handedTerm + 1 && x == handedTo) { Reach(RcHandedOver); }
    if (t == handedTerm + 1 && x != handedTo) { Reach(RcHandedToAnother); }
  }

  // =========================================================================
  // > [cluster] *What a node keeps in memory* *Following in a term* *A node on an abandoned history*
  // =========================================================================

  fun FollowerSteps() {
    var n: int; var x: int; var t: int; var k: int;
    while (n < c.nodes) {
      foreach (t in keys(named)) {
        if (t > term[n] && !StillRuns(n) && In(members, n)) { Can(kAdopt, n, t); }
      }
      x = 0;
      while (x < c.nodes) {
        if (x != n && n + 1 != heldBack && Serves(x) && (In(ListOf(x), n) || Of(n, x) in joining || Outsider(n))) { StepsTowards(n, x); }
        x = x + 1;
      }
      if (Copying(n)) {
        if ((Is(PullAcrossSwap) || Is(PromiseAcrossSwap)) && ghost == 0) { Can(kReadPosition, n, 0); }
        if (copy[n].complete || !c.names) { Can(kSwap, n, 0); } else { Can(kCopyComplete, n, 0); }
      }
      n = n + 1;
    }
    foreach (k in keys(slices)) {
      Can(kIngest, NodeOf(k), TermOf(k));
      if (throws < c.throws && Continues(slices[k].entries, NodeOf(k))) { Can(kIngestThrows, NodeOf(k), TermOf(k)); }
    }
  }

  // > [cluster] "Each node other than the leader runs one pull loop over Transport"
  // It asks for nothing more until it is through with a slice. A copy may be swapped in meanwhile.
  fun Ingesting(n: int): bool {
    var k: int;
    foreach (k in keys(slices)) { if (NodeOf(k) == n) { return true; } }
    return false;
  }

  // The variants in which a node outside the list of the leader is not refused.
  fun Outsider(n: int): bool {
    return Is(RemovedServed) || Is(RemovedCounted) || Is(OutsidersConfirm);
  }

  // What passes between node n and x, which leads.
  // > [cluster] "The node fetches a copy, whatever its directory holds."
  fun StepsTowards(n: int, x: int) {
    if (term[n] == leads[x] && !(n in hidden) && !Ingesting(n) && !(n in stopped && Is(OutsidersConfirm))) {
      if (has[n] && OnHistory(log[n], log[x]) && Served(x, n, sizeof(log[n]))) {
        if (HasNews(x, n)) {
          Can(kPull, n, x);
          if (c.cuts && sizeof(log[x]) > sizeof(log[n]) + 1) { Can(kPullOne, n, x); }
          if (repeats < c.repeats) { Can(kKeepSlice, n, x); }
          if (throws < c.throws && !c.late && Continues(log[x], n)) { Can(kPullThrows, n, x); }
        }
        if ((c.vacuums > 0 || !In(ListOf(x), n) || Is(AckBeforeOwnMarker)) && !Reported(x, n)) { Can(kReport, n, x); }
      } else {
        if (c.rewind && has[n] && !OnHistory(log[n], log[x]) && !(Of(n, x) in joining)) {
          if (CanRewind(n, x)) {
            if (Is(PromiseAcrossSwap) && ghost == 0) { Can(kReadPosition, n, 0); }
            Can(kRewind, n, x);
          }
        }
        if (!CopiesFrom(n, x) && !(Is(StopForked) && !has[n])) {
          if (Is(PartialCopyCounts) && !has[n]) { Can(kPullOne, n, x); } else { Can(kCopy, n, x); }
          if (repeats < c.repeats) { Can(kKeepCopy, n, x); }
          if (Is(CopyAnswered) && Of(n, leads[x]) in copiesAgain) { Can(kCopyAnswered, n, leads[x]); }
        }
        if (has[n] && Is(ForkedLearns) && CanLearn(n, Committed(x))) { Can(kForkedLearns, n, x); }
        if (has[n] && Is(CountRefused) && !Reported(x, n)) { Can(kReport, n, x); }
      }
    }
    if (Is(RewindUnregistered) && c.rewind && term[n] != leads[x] && has[n]
        && !(n in hidden) && !Ingesting(n) && !OnHistory(log[n], log[x])
        && Agree(log[n], log[x], 0) > 0 && Agree(log[n], log[x], 0) < sizeof(log[n])) {
      Can(kRewind, n, x);
    }
    // > [cluster] "The leader asks the members to CONFIRM(term, nonce) with a fresh nonce"
    // A degraded node still confirms.
    if (q.at == AtLeader && q.leader == x && !(n in q.confirmed) && (has[n] || Is(EmptyConfirms))
        && (In(ListOf(x), n) || Is(OutsidersConfirm))
        && (term[n] == leads[x] || (Is(ConfirmAnyTerm) && term[n] > leads[x]))) {
      Can(kConfirm, n, x);
    }
  }

  // A copy is on its way to n that it does not give up for one from x.
  // > [cluster] "The copy comes from the leader of the term the node is in when it begins."
  fun CopiesFrom(n: int, x: int): bool {
    return Copying(n) && (copy[n].from == x || Is(CopyKeptForAnother) || Is(CopyWaitsForEver));
  }

  // n has an answer from the leader of its term, or finds that one registered.
  // > [cluster] "To save time it is also abandoned if another leader registers or the copy stalls. A higher term with the same leader does not end it."
  // Until then it may still be completed and swapped in, also while a node is named that never leads.
  fun LearnLeader(n: int, x: int) {
    if (Copying(n) && !CopiesFrom(n, x)) { Reach(RcCopyOfAnother); GiveUpCopy(n); }
  }

  // > [cluster] "A node that meets a higher term reads the record and adopts it before doing anything else."
  fun Adopt(n: int, t: int) {
    StepDown(n);
    term[n] = t;
    RefuseSlices(n);
  }

  // > [cluster] "Nothing of another term is acted on, with two exceptions: a slice already inside ingest() may finish, and a copy may go on"
  fun RefuseSlices(n: int) {
    var k: int;
    if (c.late) { return; }
    foreach (k in keys(slices)) { if (NodeOf(k) == n && TermOf(k) < term[n]) { slices -= (k); } }
  }

  // > [cluster] "The reply carries the slice, the leader's committed position, the leader's vacuum bound"
  fun PullFrom(x: int, n: int, one: bool) {
    SendSlice(x, n, one);
    if (!c.late || over) { Ingest(leads[x], n); }
  }

  fun SendSlice(x: int, n: int, one: bool) {
    var cut: int;
    LearnLeader(n, x);
    cut = sizeof(log[x]);
    if (one) { cut = Min(cut, sizeof(log[n]) + 1); }
    assert dropped[x] <= sizeof(log[n]), "V1 the leader has vacuumed past the node's position";
    if (LeaderKeepsTrack()) { toldLast[Of(n, leads[x])] = Committed(x); }
    slices[Of(n, leads[x])] = Slice(x, cut);
  }

  fun Slice(x: int, cut: int): tSlice {
    return (entries = First(log[x], cut), committed = Committed(x), bound = RetainAfter(x),
            markerPos = LastMarkerPosition(log[x]));
  }

  // ingest(): the slice continues this node's history, or nothing is written.
  // Then the next pull, which reports the new position.
  fun Ingest(t: int, n: int) {
    var m: tSlice; var p: int; var prev: int; var q: int;
    m = slices[Of(n, t)];
    slices -= (Of(n, t));
    if (role[n] != Following || n in hidden) { return; }
    p = Min(sizeof(log[n]), sizeof(m.entries));
    if (MarkerAt(log[n], p) != MarkerAt(m.entries, p)) {
      if (Is(LearnWithoutIngest) && t == term[n]) { Learn(n, m.committed); }
      if (Is(CarriesNotIngested) || Is(CarriesAll)) { carries[n] = m.committed; }
      return;
    }
    assert IsPrefix(First(log[n], p), m.entries), "E1 same marker, different entries";
    if (sizeof(m.entries) > sizeof(log[n])) {
      if (t < term[n]) { Reach(RcLateSlice); }
      if (!Is(CopyKeptOnIngest)) { GiveUpCopy(n); }
      prev = sizeof(log[n]);
      log[n] = m.entries;
      has[n] = true;
      doubted -= (n);
      if (Is(NoUnitBoundarySnapshots)) {
        Snapshot(n);
      } else {
        // Capture a persistent-tree snapshot at every commit-unit boundary
        // >= max(m.committed, leader_marker_seq) (plus one end-of-slice
        // snapshot if the slice ends below that threshold) inside one synced ingest().
        q = prev + 1;
        while (q <= sizeof(log[n])) {
          if (q >= Max(m.committed, m.markerPos) || q == sizeof(log[n])) { SnapshotAt(n, q); }
          q = q + 1;
        }
      }
      p = MarkerAt(log[n], sizeof(log[n]));
      if (p != 0 && !(p in everRegistered)) { Reach(RcUnregisteredSpread); }
    }
    if (t == term[n]) {
      // > [cluster] "A waiting PULL is answered as soon as there are new entries, or committed > last_committed, or vacuum_bound > last_vacuum_bound"
      // Pull carries the last used committed and vacuum bound, reset to 0 after restart or swap.
      if (c.vacuums > 0) { bound[n] = Max(bound[n], m.bound); }
      if (c.idle) { carries[n] = m.committed; }
      Report(n);
      Learn(n, m.committed);
    } else {
      // > [cluster] "If the term changed while ingest() ran, the ingested entries stay and nothing else in the reply is used."
      if (Is(ReportOldTerm)) { pulls[Of(n, t)] = MyPull(n); }
      if (Is(LearnOldTerm)) { Learn(n, m.committed); }
    }
    if (Is(ReadLiveState)) { Show(n, log[n]); }
  }

  // Whether these entries go on where the log of n ends.
  fun Continues(entries: seq[int], n: int): bool {
    return sizeof(entries) > sizeof(log[n]) && role[n] == Following && !(n in hidden)
        && MarkerAt(log[n], sizeof(log[n])) == MarkerAt(entries, sizeof(log[n]));
  }

  // ingest() throws: nothing from the slice is visible, and its entries may be in the file
  // (CONTRACT.md).
  // > [cluster] "If a copy is given up before the swap begins, rename .copy-ready back to .copy-staging and fsync the parent before leading, ingesting, or resuming."
  fun IngestThrows(t: int, n: int) {
    var l: seq[int]; var i: int;
    throws = throws + 1;
    i = sizeof(log[n]);
    while (i < sizeof(slices[Of(n, t)].entries)) { l += (sizeof(l), slices[Of(n, t)].entries[i]); i = i + 1; }
    slices -= (Of(n, t));
    if (!Is(CopyKeptOnThrow)) { GiveUpCopy(n); }
    hidden[n] = l;
  }

  // > [cluster] "A node reads its term and its durable position (durable_sequence() and its marker there) together"
  fun Report(n: int) {
    var k: int;
    k = Of(n, term[n]);
    if (LeaderOf(term[n]) < 0 || LeaderOf(term[n]) == n) { return; }
    LearnLeader(n, LeaderOf(term[n]));
    if (k in pulls && pulls[k].pos >= sizeof(log[n]) && pulls[k].marker == MyPull(n).marker) { return; }
    pulls[k] = MyPull(n);
    if (Is(PullAcrossSwap)) { readBefore -= (n); }
  }

  // > [cluster] "The position, the marker there and the marker list that a node reports are of one directory at one moment."
  fun MyPull(n: int): tPull {
    if (Is(PullAcrossSwap) && n in readBefore) { return (pos = readBefore[n], marker = MarkerAt(log[n], sizeof(log[n]))); }
    return (pos = sizeof(log[n]), marker = MarkerAt(log[n], sizeof(log[n])));
  }

  // Whether the leader x has the position of n, or a pull with it is on its way.
  fun Reported(x: int, n: int): bool {
    var k: int;
    k = Of(n, leads[x]);
    return (k in pulls && pulls[k].pos >= sizeof(log[n]))
        || (reported[x][n] >= sizeof(log[n]) && !(Is(CountRefused) && k in pulls));
  }

  // > [cluster] "A committed position is used only if the leader accepted the pull it answers, and beyond the end of the log that the pull reported only after the slice is ingested."
  // Node fetches a copy into <dir>.copy-staging because it has no data or was told it forked.
  fun FetchCopy(n: int, x: int) {
    GiveCopy(n, x);
    if (has[n]) {
      if (Is(CarriesRefused) || Is(CarriesAll)) { carries[n] = Committed(x); }
      if (Is(RemoveForked) || Is(RemoveForkedCounts) || Is(StopForked)) { Empty(n); }
      if (Is(StopForked)) { return; }
    }
    copy[n] = CopyOf(x);
    if (c.deny == RcCopyGoesOn) { ghost = term[n]; }
  }

  // > [cluster] "A committed position never goes back."
  // > [cluster] "A node being added counts too, at 0 until the leader has given it a copy begun after add_member, then at the end of that copy, and then at what it reports in accepted pulls. A further copy does not raise it."
  fun GiveCopy(n: int, x: int) {
    var was: int; var k: int;
    k = Of(n, x);
    if (k in joining) {
      if (joining[k] == 0 || Is(JoinerRaised)) { joining[k] = sizeof(log[x]); reported[x][n] = 0; }
      return;
    }
    was = Committed(x);
    reported[x][n] = 0;
    if (Reaches(x) < was) { kept[x] = was; }
  }

  fun CopyOf(x: int): tCopy {
    return (entries = log[x], dropped = dropped[x], vfloor = vfloor[x], complete = false, undone = false, from = x);
  }

  // The node has a copy that may be swapped in.
  fun Copying(n: int): bool { return n in copy && !copy[n].undone; }

  // > [cluster] "Close the live DB."
  // > [cluster] "Snapshots above the old committed position are dropped when the directory is swapped."
  // Dirs.p has the renames one by one. The swap is over when the node pulls again.
  fun SwapIn(n: int) {
    var k: int;
    if (c.deny == RcCopyGoesOn && ghost > 0 && term[n] > ghost && LeaderOf(term[n]) == copy[n].from) { Reach(RcCopyGoesOn); }
    // > [cluster] "The leader refuses its pulls until it has served that copy"
    // This one was begun before, or GiveCopy() has noted it.
    k = Of(n, copy[n].from);
    if (k in joining && joining[k] == 0) {
      Reach(RcEarlierCopy);
      if (Is(EarlierCopyCounts)) { joining[k] = sizeof(copy[n].entries); }
    }
    if (!copy[n].complete) { FetchTheRest(n); }
    PutInPlace(n);
    Report(n);
  }

  // > [cluster] "A copy is of one directory: a leader that restarted or swapped its own directory since the copy began aborts serving it, so files of two histories are never mixed."
  // Without the rule the files that the node has not fetched yet are of what the leader has now.
  fun FetchTheRest(n: int) {
    if (Is(CopyOfTwoDirectories)) { copy[n].entries = WithTheRest(copy[n].entries, log[copy[n].from]); }
  }

  // A file for each sequence. The log was `begun` at first, and goes on with another history now.
  fun WithTheRest(begun: seq[int], now: seq[int]): seq[int] {
    if (IsPrefix(begun, now)) { return begun; }
    while (sizeof(begun) < sizeof(now)) { begun += (sizeof(begun), now[sizeof(begun)]); }
    return begun;
  }

  fun PutInPlace(n: int) {
    var taken: tCopy;
    taken = copy[n];
    copy -= (n);
    if (Is(RenamesUnsynced) && has[n]) {
      copy[n] = (entries = log[n], dropped = dropped[n], vfloor = vfloor[n], complete = true, undone = true, from = n);
    }
    if (c.deny == RcCopiedVotes && !has[n]) { ghost = n * 2 + 1; }
    log[n] = taken.entries;
    dropped[n] = taken.dropped;
    vfloor[n] = taken.vfloor;
    unclampedDrop[n] = false;
    has[n] = true;
    hidden -= (n);
    doubted -= (n);
    if (!Is(KeepUnshown)) { snaps[n] = default(seq[seq[int]]); }
    Snapshot(n);
    if (Is(ShownAtOnce)) { Show(n, log[n]); }
    if (!Is(CarriesOverSwap) && !Is(CarriesAll)) { carries[n] = 0; }
    // > [cluster] "resets its vacuum bound to 0"
    if (!Is(BoundKept)) { bound[n] = 0; }
  }

  // > [cluster] "If a copy is given up before the swap begins, rename .copy-ready back to .copy-staging and fsync the parent before leading, ingesting, or resuming."
  fun GiveUpCopy(n: int) {
    if (!Copying(n)) { return; }
    if (copy[n].complete) { Reach(RcGivenUp); }
    if (copy[n].complete && (Is(RenamesUnsynced) || Is(GivenUpUnsynced))) { copy[n].undone = true; return; }
    copy -= (n);
  }

  // Whether node n can rewind its forked tail to the common prefix with leader x
  // via offline DB::truncate_after instead of streaming a full copy.
  fun CanRewind(n: int, x: int): bool {
    var s: int;
    s = Agree(log[n], log[x], 0);
    if (s <= 0 || s >= sizeof(log[n])) { return false; }
    if (s < dropped[x]) { return false; }
    if (s < shows[n]) { return false; }
    if (s < vfloor[n] && !Is(RewindPastVacuum)) { return false; }
    return true;
  }

  // > [cluster] *Fast path: offline tail rewind (DB::truncate_after)*
  // > [cluster] "A node never truncates against an unregistered leader or an older term."
  // Rewinds a forked follower to the exact common prefix shared with a registered leader of
  // its current term.
  fun Rewind(n: int, x: int) {
    var s: int;
    s = Agree(log[n], log[x], 0);
    assert s >= vfloor[n] && !unclampedDrop[n], "V1 rewind past vacuum floor lost superseded data";
    assert s >= shows[n], "A2 rewind dropped a committed entry already shown";
    Reach(RcRewound);
    GiveUpCopy(n);
    log[n] = First(log[n], s);
    hidden -= (n);
    doubted -= (n);
    if (!Is(KeepUnshown)) { snaps[n] = default(seq[seq[int]]); }
    Snapshot(n);
    if (!Is(CarriesOverSwap) && !Is(CarriesAll)) { carries[n] = 0; }
    if (!Is(BoundKept)) { bound[n] = 0; }
    Report(n);
  }

  // > [cluster] "One without data promises nothing, confirms nothing, and cannot be named."
  fun Empty(n: int) {
    log[n] = default(seq[int]);
    dropped[n] = 0;
    vfloor[n] = 0;
    unclampedDrop[n] = false;
    has[n] = Is(EmptyNodeCounts) || Is(RemoveForkedCounts);
    copy -= (n);
  }

  // =========================================================================
  // > [cluster] *Settling Unknown with wait() and catch_up()* *Commit outcomes and lost replies*
  // =========================================================================

  fun ClientSteps() {
    var n: int; var x: int;
    while (n < c.nodes) {
      if (q.at == NoQuestion && asks < c.asks && has[n] && Runs(n)) {
        if (c.reads) { Can(kAsk, n, 0); }
        if (c.refusals) { Can(kAskByPlan, n, 0); }
      }
      if (c.request && plan.at == NotSent && term[n] in named && Runs(n)) { Can(kSendPlan, n, 0); }
      if (plan.at == Sent && role[n] == Leading && TakesPlans(n) && named[plan.term] == n
          && (leads[n] == plan.term || Is(PlanWithoutTerm)) && Hears(n, plan.node)) {
        Can(kPlanArrives, n, 0);
      }
      if (plan.at == Hanging && plan.by == n && role[n] == Leading && !(n in hidden)) { Can(kPlanLands, n, 0); }
      if (HasTaken(n) && role[n] == Following) {
        if (plan.at == Hanging && plan.by == n) { Can(kPlanEnds, n, 0); } else { Can(kPlanEnds, n, 1); }
      }
      n = n + 1;
    }
    if (q.at == OnItsWay) {
      x = LeaderOf(term[q.node]);
      if (x >= 0 && role[x] == Leading && has[q.node] && OnHistory(log[q.node], log[x])
          && Hears(x, q.node) && !SettleWaits(x)) {
        Can(kQuestionArrives, q.node, x);
      }
    }
    // > [cluster] "The calling node waits until it shows that position."
    if (q.at == Answered && has[q.node]
        && (Is(ReturnsEarly) || (shows[q.node] >= q.position && MarkerAt(log[q.node], q.position) == q.marker))) {
      Can(kReturns, q.node, 0);
    }
  }

  // > [cluster] "If the request is running, it waits and returns when it ends."
  // > [cluster] "A session ends when its leader steps down."
  // So a leader of a later term does not know the request, though it may be the same node.
  fun SettleWaits(x: int): bool {
    return q.settles && plan.at == Hanging && plan.by == x && plan.term == leads[x] && !Is(NoSettle);
  }

  // The leader x takes requests of n: a member, or one that is being added.
  fun Hears(x: int, n: int): bool { return n == x || In(ListOf(x), n) || Of(n, x) in joining; }

  // catch_up() on node n, or a commit() there whose plan will be refused, or
  // writes nothing.
  fun AskQuestion(n: int, byPlan: bool) {
    asks = asks + 1;
    q.at = OnItsWay;
    q.byPlan = byPlan;
    q.node = n;
    q.before = sizeof(acked);
    asksForWait = c.waits && (baseAt != NotTaken || Is(WaitOnRunningAsk));
    q.settles = plan.at != NotSent && plan.node == n && !byPlan;
  }

  // > [cluster] "Settle every request of this node whose commit() returned Unknown (and not commits still running on other threads)."
  // > [cluster] "On the leader: check that the engine is healthy first, then take the end of its log (including its own marker)."
  // > [cluster] "The leader asks the members to CONFIRM(term, nonce) with a fresh nonce"
  // For a plan the check comes first, against the same log.
  fun QuestionArrives(x: int) {
    var i: int;
    q.at = AtLeader;
    q.leader = x;
    q.position = sizeof(log[x]);
    q.checked = q.position;
    q.confirmed[x] = true;
    if (Is(AnswerKnownCommit)) { q.position = Max(shows[x], 0); }
    if (Is(AnswerCommitted) && Committed(x) > 0) { q.position = Committed(x); }
    if (Is(RefusalKnownCommit)) { q.position = Committed(x); }
    if (Is(ConfirmedEarlier)) {
      while (i < c.nodes) {
        if (i != x && reported[x][i] >= LastMarkerPosition(log[x])) { q.confirmed[i] = true; }
        i = i + 1;
      }
    }
    if (q.settles && plan.at == Sent && plan.term == leads[x] && !Is(NoSettle)) {
      Reach(RcRefusedUnknown);
      plan.at = Settled;
    }
    Answer();
  }

  // > [cluster] "waits for replies from a majority (itself included)."
  // > [cluster] "The leader waits until that position is committed, and replies."
  fun Answer() {
    if (q.at != AtLeader) { return; }
    if (Confirmations() < MajorityOf(ListOf(q.leader)) && !Is(AnswerUnconfirmed) && !Is(RefusalUnconfirmed)) { return; }
    if (Is(AnswerPositionLast)) {
      if (Committed(q.leader) == 0) { return; }
      q.position = Committed(q.leader);
    }
    if (Committed(q.leader) < q.position && !Is(RefusalUncommitted)) { return; }
    if (q.byPlan) { Refused(); return; }
    q.marker = MarkerAt(log[q.leader], q.position);
    q.at = Answered;
    q.leader = 0;
    q.confirmed = default(map[int, bool]);
  }

  // > [cluster] "Commits and confirmations are counted on the leader's list only."
  fun Confirmations(): int {
    var n: int; var r: int;
    foreach (n in keys(q.confirmed)) {
      if (n == q.leader || Is(OutsidersConfirm) || In(ListOf(q.leader), n)) { r = r + 1; }
    }
    return r;
  }

  // The leader stepped down. catch_up() asks again, in the next term.
  // > [cluster] "If confirmation or commit fails before the deadline, the answer is NotApplied."
  fun Unanswered() {
    if (q.byPlan) { Reach(RcRefusedStale); q = NobodyAsks(); return; }
    q.at = OnItsWay;
    q.leader = 0; q.position = 0; q.checked = 0;
    q.confirmed = default(map[int, bool]);
  }

  // > [cluster] "A plan that wrote nothing is answered as catch_up() is (confirmed on a majority), and the call does not wait for here."
  fun Refused() {
    var l: seq[int];
    if (Is(RefusalCheckedLast)) { q.checked = sizeof(log[q.leader]); }
    l = Commits(log[q.leader], q.checked);
    assert OneLine(l, acked), format("A2 a refusal tells of {0}, acknowledged {1}", l, acked);
    assert q.checked >= q.before,
      format("A3 {0} was acknowledged before the commit() began, it was checked at {1}", q.before, q.checked);
    if (sizeof(l) > Max(sizeof(acked), sizeof(shown))) { shown = l; }
    if (leads[q.leader] > 1) { Reach(RcRefused); }
    q = NobodyAsks();
  }

  // catch_up() returns, and the next read is what the application goes by.
  fun Returns(n: int) {
    assert shows[n] >= q.before,
      format("A3 {0} was acknowledged before catch_up() began, it shows {1}", q.before, shows[n]);
    if (q.settles && verdict == 0) {
      verdict = 1;
      if (100 in First(log[n], shows[n])) { verdict = 2; Reach(RcAppliedUnknown); }
      if (verdict == 1 && plan.at == Applied) { Reach(RcAbandonedUnknown); }
      if (verdict == 1 && plan.at == Hanging) { Reach(RcHung); }
    }
    if (q.settles && term[n] > plan.term) { Reach(RcAnsweredLater); }
    if (asksForWait && baseAt != NotTaken && waited == NoAnswer) { WaitAsked(n); }
    asksForWait = false;
    q = NobodyAsks();
  }

  // Whether n has taken a plan while it led, and its engine has not admitted it yet. It may hang
  // there for any time or for ever, also after n has stepped down.
  fun HasTaken(n: int): bool {
    return (plan.at == Hanging && plan.by == n) || (baseAt == Checked && baseBy == n);
  }

  // The plan reached the leader, late or not, and is applied now; its reply never arrives.
  // > [cluster] "Carries at if the leader gave one."
  fun PlanLands(x: int) {
    log[x] += (sizeof(log[x]), 100);
    plan.at = Applied;
    plan.by = 0;
    plan.position = sizeof(log[x]);
    plan.marker = MarkerAt(log[x], plan.position);
    TookPlan(x);
    Snapshot(x);
    if (Alone(x)) { Acknowledge(x, sizeof(log[x])); }
  }

  // It comes to the engine of a node that does not lead any more: that one refuses it, and nothing
  // is written.
  // > [cluster] "and NotApplied for a plan that wrote nothing"
  fun PlanEnds(n: int, onBase: bool) {
    if (onBase) { baseAt = Taken; baseBy = 0; return; }
    plan.at = Settled;
    plan.by = 0;
    if (c.deny == RcHungLeadsAgain && verdict == 1) { ghost = n + 1; }
  }

  // > [cluster] "once a catch_up() called after it succeeds, a read on this node is conclusive: the write is there, or it never will be."
  fun Conclusive(l: seq[int]) {
    assert verdict != 1 || !(100 in l), format("A4 read as absent, now in {0}", l);
  }

  // =========================================================================
  // > [cluster] *What snapshot() and db() guarantee*
  // > [cluster] "SnapshotCheck::admit() in the engine checks the snapshot's sequence and marker against the head before checking any guard or write set, returning PlanRefusal::TooOld if the snapshot came from a replaced database or another history"
  // An application takes one snapshot of a node's live state at any time and keeps it,
  // whatever happens to the node. It may ask any node and any leader about it, more than
  // the text allows: a plan is given to the node that the snapshot is from.
  // =========================================================================

  fun ApplicationSteps() {
    var n: int;
    if (!c.base) { return; }
    while (n < c.nodes) {
      if (baseAt == NotTaken && has[n] && Runs(n)) { Can(kTake, n, 0); }
      if (baseAt == Taken && !c.waits && role[n] == Leading && TakesPlans(n) && !(n in hidden)) {
        if (OnThisHistory(n)) { Can(kCheckBase, n, 0); }
        else if (sizeof(base) <= sizeof(log[n])) { Reach(RcBaseRefused); }
      }
      if (baseAt == Checked && baseBy == n && role[n] == Leading && !(n in hidden)) { Can(kCommitBase, n, 0); }
      if (baseAt != NotTaken && waited == NoAnswer && c.reads && has[n] && Runs(n)
          && (HasPosition(n, sizeof(base)) || IsBelowElsewhere(n) || (c.waits && IsAbandoned(n)))) {
        Can(kWait, n, 0);
      }
      n = n + 1;
    }
  }

  // > [cluster] "The node's latest state"
  // A sync = true write is never visible before it is durable (CONTRACT.md), and one that
  // threw is not visible: it is the log.
  fun TakeBase(n: int) {
    base = log[n];
    baseAt = Taken;
    // For the reach rows: it has a write that no leader has acknowledged and no node shows.
    if (LooksAtBase() && base[sizeof(base) - 1] > 0 && sizeof(base) > Max(sizeof(acked), sizeof(shown))) { ghost = 1; }
  }

  fun LooksAtBase(): bool { return c.deny == RcBaseLater || c.deny == RcBaseReached || c.deny == RcBaseOther; }

  // > [cluster] "returning PlanRefusal::TooOld if the snapshot came from a replaced database or another history"
  // Without the marker check, the plan would pass as if nothing had changed: the engine finds
  // no write after that sequence that touches what the plan read. Whether it finds one is
  // left open, so a plan that passes may be refused all the same, and then the application
  // goes on as if it had not sent it.
  fun OnThisHistory(x: int): bool {
    if (Is(BaseBySequence)) { return sizeof(base) <= sizeof(log[x]); }
    return OnHistory(base, log[x]);
  }

  // apply_batch, which may come long after the check, but in the same term: MayPromote()
  // ensures every earlier-term plan ended before a new leader promotes.
  fun CommitBase(x: int) {
    log[x] += (sizeof(log[x]), 101);
    baseAt = Placed;
    baseBy = 0;
    TookPlan(x);
    Snapshot(x);
    if (Alone(x)) { Acknowledge(x, sizeof(log[x])); }
  }

  // > [cluster] "status().committed and wait(..., Ack::Majority) speak of what is shown"
  fun HasPosition(n: int, p: int): bool {
    if (Is(WaitOnHeld)) { return sizeof(log[n]) >= p; }
    return shows[n] >= p;
  }

  // WaitBelow: the position is above what n shows, whose marker there is another one.
  fun IsBelowElsewhere(n: int): bool {
    return Is(WaitBelow) && shows[n] >= 0 && MarkerAt(log[n], shows[n]) != MarkerAt(base, sizeof(base));
  }

  // > [cluster] "its snapshot's sequence() and marker() form a Position."
  // A client asks a node to wait() for it.
  fun WaitForBase(n: int) {
    var p: int;
    p = sizeof(base);
    if (HasPosition(n, p) && (MarkerAt(log[n], p) == MarkerAt(base, p) || Is(WaitBySequence))) { waited = ReachedIt; }
    else { waited = IsOther; if (shows[n] < p) { Reach(RcWaitBelow); } }
    CheckReached();
  }

  // For both levels: a marker that the committed history should have by now, and does not.
  // > [cluster] "m.since_sequence <= min(seq, S_c)"
  // > [cluster] "committed_marker_at(min(seq, S_c)) != m"
  fun IsAbandoned(n: int): bool {
    var k: int;
    k = shows[n];
    if (Is(WaitOtherOnHeld)) { k = sizeof(log[n]); }
    if (Is(WaitOnlyAtEnd) && k < sizeof(base)) { return false; }
    k = Min(k, sizeof(base));
    return k >= LastMarkerPosition(base) && MarkerAt(log[n], k) != MarkerAt(base, sizeof(base));
  }

  // > [cluster] "If that succeeds and the node does not show p, the answer is OtherHistory."
  // The node shows all that the leader had after wait() was called.
  fun WaitAsked(n: int) {
    if (Shows(n)) { waited = ReachedIt; }
    else {
      if (LastMarkerPosition(base) > shows[n]) { Reach(RcWaitAsked); }
      waited = IsOther;
      assert !IsPrefix(base, acked), format("B3 wait() returned OtherHistory for {0}, acknowledged {1}", base, acked);
    }
    CheckReached();
  }

  fun Shows(n: int): bool {
    return shows[n] >= sizeof(base) && MarkerAt(log[n], sizeof(base)) == MarkerAt(base, sizeof(base));
  }

  // No write comes any more, and node n shows all that the leader x has.
  // That the leader's answer arrives is A6 and tcCatchUpIdle; what it then decides is WaitAsked.
  fun WaitIdle(n: int, x: int) {
    if (!c.waits || baseAt == NotTaken || waited != NoAnswer || !has[n]) { return; }
    assert Shows(n) || IsAbandoned(n) || (LastMarkerPosition(base) > shows[n] && !Is(WaitNeverAsks)),
      format("B4 wait() for {0} never ends on node {1}, which shows {2} of {3}", base, n, shows[n], log[n]);
    assert Shows(n) == OnHistory(base, log[x]),
      format("B4 wait() for {0} on node {1}, the leader has {2}", base, n, log[x]);
  }

  fun CheckReached() {
    var had: seq[int];
    had = Commits(base, sizeof(base));
    assert waited != ReachedIt || IsPrefix(had, acked) || IsPrefix(had, shown),
      format("B2 wait() returns Reached for {0}, acknowledged {1}, shown {2}", base, acked, shown);
    if (ghost == 1 && waited == ReachedIt) { Reach(RcBaseReached); }
    if (ghost == 1 && waited == IsOther) { Reach(RcBaseOther); }
  }

  // l is acknowledged, or shown, or the log of a new leader.
  // > [cluster] "Once wait(pos, timeout, Ack::Majority) returns Reached, everything in that snapshot (and every changes_since entry up to it) is majority-committed. OtherHistory means its tail was abandoned."
  // > [cluster] "If commit(..., Ack::Majority) returns Committed, everything it read is majority-committed because the engine verified its base is on the same history."
  fun LookAtBase(l: seq[int], leader: bool) {
    var i: int; var had: seq[int];
    if (baseAt == NotTaken) { return; }
    had = Commits(base, sizeof(base));
    if (waited == ReachedIt) {
      assert IsPrefix(had, l) || (!leader && IsPrefix(l, had)), format("B2 wait() returned Reached for {0}, now {1}", base, l);
    }
    if (waited == IsOther) { assert !IsPrefix(base, l), format("B3 wait() returned OtherHistory for {0}, now {1}", base, l); }
    if (leader || !(101 in l)) { return; }
    while (l[i] != 101) { i = i + 1; }
    if (ghost == 1) { Reach(RcBaseLater); }
    assert IsPrefix(base, First(l, i)), format("B1 the plan read {0}, and is Committed in {1}", base, l);
  }

  // =========================================================================
  // commit() with Ack::Caller.
  // =========================================================================

  // > [cluster] "it has to be synced here while the node is still in the term whose leader wrote it."
  // > [cluster] "If the node has adopted a higher term, the answer is here = false, even if it holds at."
  // On the leader it returns once its own log has the write; not after a restart.
  fun CallerSteps() {
    var n: int; var m: int;
    if (!c.caller || hasCalled) { return; }
    while (n < c.nodes) {
      m = MarkerAt(log[n], sizeof(log[n]));
      if (has[n] && !(n in hidden) && log[n][sizeof(log[n]) - 1] > 0 && m in registered
          && (registered[m] == term[n] || Is(CallerAnyTerm))
          && (Serves(n) || named[registered[m]] != n) && !(c.here && Serves(n))) {
        Can(kCallerReturns, n, 0);
      }
      n = n + 1;
    }
  }

  // > [cluster] "the caller was cut off together with the old leader, and commit() returned after the others had named a new one"
  fun CallerReturns(n: int) {
    var t: int;
    hasCalled = true;
    if (!c.fold) { calledBy = n; }
    foreach (t in keys(named)) {
      if (t > term[n] && !IsPrefix(log[n], log[named[t]])) {
        Reach(RcCallerLate);
        LoseCalled(log[n], false);
        return;
      }
    }
    called = log[n];
  }

  // > [cluster] "and the controller had the promise of a node that held the write when it promised, before it named the new leader, and the highest-ranked node can lead."
  // C1, when node n is named. What a node got since it promised ranks higher than its promise.
  fun LookAtCalled(n: int) {
    var p: int; var holders: int; var caller: bool;
    foreach (p in keys(promises)) {
      if (IsPrefix(called, log[NodeOf(p)]) && RankOf(p) >= Rank(called)) {
        holders = holders + 1;
        caller = caller || NodeOf(p) == calledBy;
      }
    }
    if (!IsPrefix(called, log[n])) { LoseCalled(called, holders > 0); }
    else if (holders == 1 && caller) { Reach(RcCallerKept); }
  }

  fun LoseCalled(l: seq[int], promised: bool) {
    assert !promised && !c.here && !IsPrefix(l, acked),
      format("C1 Ack::Caller acknowledged {0}, and the node named for term {1} does not have it", l, recTerm);
    Reach(RcCallerLost);
    called = default(seq[int]);
  }

  // =========================================================================
  // Messages delivered twice, the second time at any later moment. What a promise, a
  // request for one and a confirmation do is kept until the term is raised, or until the
  // question is answered: World uses them as often as it likes, and a second one changes
  // nothing. A question has a number, so what comes later is not used
  // (ConfirmedEarlier is the variant without it). Here are the others: a pull, a slice and a
  // request for a copy.
  // =========================================================================

  fun RepeatedSteps() {
    var k: int; var x: int; var n: int;
    if (c.repeats == 0) { return; }
    foreach (k in keys(pulls)) { if (repeats < c.repeats) { Can(kKeepPull, NodeOf(k), TermOf(k)); } }
    foreach (k in keys(pullsAgain)) {
      x = LeaderOf(TermOf(k));
      if (x >= 0 && role[x] == Leading) { Can(kPullAgain, NodeOf(k), TermOf(k)); }
    }
    foreach (k in keys(slicesAgain)) {
      n = NodeOf(k);
      if (term[n] == TermOf(k) && has[n] && role[n] == Following && !(k in slices)) { Can(kSliceAgain, n, TermOf(k)); }
    }
    foreach (k in keys(copiesAgain)) {
      x = LeaderOf(TermOf(k));
      if (x >= 0 && Serves(x) && Hears(x, NodeOf(k))) { Can(kCopyAgain, NodeOf(k), TermOf(k)); }
    }
  }

  fun PullAgain(t: int, n: int) {
    var x: int; var was: int; var m: tPull;
    x = LeaderOf(t);
    m = pullsAgain[Of(n, t)];
    pullsAgain -= (Of(n, t));
    was = reported[x][n];
    Reports(x, n, t, m);
    if (reported[x][n] > was) { Reach(RcPullAgain); }
  }

  fun SliceAgain(t: int, n: int) {
    var was: int;
    slices[Of(n, t)] = slicesAgain[Of(n, t)];
    slicesAgain -= (Of(n, t));
    was = sizeof(log[n]);
    Ingest(t, n);
    if (sizeof(log[n]) > was) { Reach(RcSliceAgain); }
  }

  // Nobody waits for the answer. The leader does what it does for any such request.
  fun CopyAgain(t: int, n: int) {
    var x: int;
    x = LeaderOf(t);
    copiesAgain -= (Of(n, t));
    if (reported[x][n] > 0) { Reach(RcCopyAgain); }
    GiveCopy(n, x);
  }

  // =========================================================================
  // > [cluster] *Restarting a node*
  // Crashes and failures: restarts, a lost disk, an engine that fails.
  // =========================================================================

  fun CrashSteps() {
    var n: int; var k: int; var i: int;
    while (n < c.nodes) {
      if (restarts < c.restarts && Forgets(n) && !(n in hidden) && Runs(n)) {
        Can(kRestart, n, 0);
        // A power cut differs only by the renames that it undoes.
        if (n in copy && copy[n].undone) { Can(kPowerCut, n, 0); }
      }
      if (losses < c.losses && has[n] && !(n in hidden) && !(Is(BackupUsed) && sizeof(log[n]) < 2)) {
        Can(kLoseDisk, n, 0);
      }
      if (Serves(n) && TakesPlans(n) && !(n in hidden) && fails < c.fails) {
        if (writes < c.writes) { Can(kWriteThrows, n, 0); }
        if (plan.at == Hanging && plan.by == n) { Can(kPlanThrows, n, 0); }
      }
      if (n in hidden && !c.full) {
        i = 0;
        while (i <= sizeof(hidden[n])) { Can(kResume, n, i); i = i + 1; }
      }
      if (n in oldMachine) {
        if (has[n] && sizeof(oldMachine[n]) > 0) { Can(kOldMachine, n, 0); }
        if (sizeof(oldMachine[n]) == 0 && LeaderOf(recTerm) >= 0) { Can(kOldCopied, n, LeaderOf(recTerm)); }
      }
      n = n + 1;
    }
    foreach (k in keys(inFlight)) {
      if (inFlight[k] == recTerm && !(recTerm in values(registered))) { Can(kRegistrationLands, 0, 0 - k); }
    }
    if (Is(RecordRestored) && recTerm == 2 && ghost == 0) { Can(kRestoreRecord, 0, 0); }
  }

  // Whether a restart would lose anything.
  fun Forgets(n: int): bool {
    return role[n] != Following || term[n] != recTerm || n in copy || tried[n] != 0 || bound[n] != 0
        || (c.reads && (shows[n] >= 0 || sizeof(snaps[n]) != 1 || sizeof(snaps[n][0]) != sizeof(log[n])));
  }

  // The process ends, and another opens the directory.
  fun Restart(n: int, powerCut: bool) {
    restarts = restarts + 1;
    if (c.deny == RcRestartedJoining && !In(members, n) && n in copy) { Reach(RcRestartedJoining); }
    StepDown(n);
    Open(n, powerCut);
  }

  // > [cluster] "A node always opens in Mode::Follower, reads TermRecord before sending or answering anything, and adopts its term."
  fun Open(n: int, powerCut: bool) {
    var k: int;
    doubted -= (n);
    foreach (k in keys(slices)) { if (NodeOf(k) == n) { slices -= (k); } }
    if (q.at != NoQuestion && q.node == n) { q = NobodyAsks(); }
    if (plan.at == Hanging && plan.by == n) { PlanEnds(n, false); }   // with its process
    if (baseAt == Checked && baseBy == n) { PlanEnds(n, true); }
    tried[n] = 0;
    bound[n] = 0;
    carries[n] = 0;
    term[n] = recTerm;
    if (Is(StartWithoutAsking)) { term[n] = 1; }
    if (n in copy && copy[n].undone && !powerCut) { copy -= (n); }
    // > [cluster] "On startup (Node::open), before opening <dir>: if <dir>.copy-ready exists"
    // > [cluster] "Then delete any .copy-staging or .copy-old directory and fsync the parent."
    if (n in copy) {
      if (c.names && copy[n].complete) { Reach(RcSwappedAtOpen); SwapIn(n); } else { copy -= (n); }
    }
    // > [cluster] "After a restart a node shows nothing until a committed position reaches everything it recovered."
    shows[n] = -1;
    snaps[n] = default(seq[seq[int]]);
    Snapshot(n);
    if (Is(ReadAllAfterRestart) || Is(ReadLiveState)) { Show(n, log[n]); }
    if (Is(OpenAsLeader) && recTerm in values(registered) && named[recTerm] == n) {
      AppendMarker(n);
      role[n] = Leading; leads[n] = recTerm; tried[n] = recTerm;
    }
  }

  // > [cluster] "A node whose disk was lost, or a new machine under the same id, starts with an empty directory and copies in the same way, counting once the copy completes."
  fun LoseDisk(n: int) {
    losses = losses + 1;
    StepDown(n);
    if (Is(OldMachineReturns)) { oldMachine[n] = log[n]; }
    if (Is(OldMachineEmptied)) { oldMachine[n] = default(seq[int]); }
    if (Is(BackupUsed)) { log[n] = First(log[n], sizeof(log[n]) - 1); } else { Empty(n); }
    Open(n, false);
  }

  // apply_batch throws on the leader. The write may be in the file; it is not in
  // durable_sequence(), and nobody sees it before resume().
  // > [cluster] "Any failure of the engine ends its leadership: it steps down, calls resume() as a follower"
  fun WriteThrows(x: int, ofPlan: bool) {
    var one: seq[int];
    fails = fails + 1;
    if (ofPlan) { one += (0, 100); plan.at = Applied; plan.by = 0; plan.position = 99; }   // Unknown, without a position
    else { writes = writes + 1; one += (0, writes); }
    hidden[x] = one;
    if (c.goesOn && !c.full) { doubted[x] = true; }
    if (!Is(FailedLeaderAnswers)) { StepDown(x); }
  }

  // > [cluster] "it steps down, calls resume() as a follower"
  // > [cluster] "A node takes a snapshot on open, resume, directory swap"
  // What reached the file is kept; what did not is cut (CONTRACT.md): that is the first
  // `there` entries. A restart does the same to the log.
  fun Resume(n: int, there: int) {
    var i: int;
    while (i < there) { log[n] += (sizeof(log[n]), hidden[n][i]); i = i + 1; }
    if (there > 0) {
      Reach(RcCameBack);
      if (there < sizeof(hidden[n])) { Reach(RcPartCameBack); }
      if (!Is(NoResumeSnapshot)) { Snapshot(n); }
    }
    hidden -= (n);
  }

  // > [cluster] "The engine starts a new history then, with a marker that belongs to no term."
  fun ResumeAndGoOn(x: int) {
    ghost = -1;
    AppendMarker(x);
  }

  // The machine that was replaced is back, with its old directory or with a copy.
  fun OldMachine(n: int) {
    StepDown(n);
    log[n] = oldMachine[n];
    oldMachine -= (n);
    copy -= (n);
    Open(n, false);
  }

  // RecordRestored: the record is put back as it was in term 1.
  fun RestoreRecord() {
    ghost = -1;
    recTerm = 1;
    named -= (2);
    registered = default(map[int, int]); registered[-1] = 1; everRegistered = default(set[int]); everRegistered += (-1); known = registered;
    promises = default(map[int, bool]);
  }

  // =========================================================================
  // > [cluster] *If the record or a majority of the disks is lost*
  // =========================================================================

  fun OperatorSteps() {
    var n: int;
    if (c.disks) { DisksLostSteps(); }
    if (c.rest && !c.again && MajorityOfDisksLost()) { Can(kRankRest, 0, 0); }
    if (c.told) { CallSteps(); }
    if (Is(LostRunning)) {
      if (decided > 0) { Can(kRecordLost, 3, 0); return; }
      foreach (n in BestMajorities(3)) { Can(kReadLogs, n, 0); Can(kReadLogs, Next(n), 0); }
      return;
    }
    if (Is(LostChooserRuns) && startedAgain && recTerm == 1 && ghost == 0) { Can(kOldChooser, 0, 0); }
    n = 0;
    if (c.lost) {
      while (n <= c.nodes) {
        Can(kRecordLost, n, 0);
        if (sizeof(hidden) > 0) { Can(kRecordLost, n, 1); }
        n = n + 1;
      }
    }
    // He may begin again also when that marker is committed and he has not seen it.
    if (gated && mayStart) { Can(kStartControllers, 0, 0); }
    if (c.again && ((!startedAgain && (!c.rest || MajorityOfDisksLost())) || (gated && !redone))) {
      n = 0;
      if (c.olds && !c.missed) { n = c.nodes; }
      while (n <= c.nodes) {
        Can(kStartAgain, n, 0);
        if (sizeof(hidden) > 0) { Can(kStartAgain, n, 1); }
        n = n + 1;
      }
    }
  }

  // The operator may take this node.
  fun Chosen(n: int) {
    LookAtBase(log[n], true);
    assert IsPrefix(acked, log[n]),
      format("A1 acknowledged {0}, the operator chose a node with {1}", acked, log[n]);
    assert IsPrefix(shown, log[n]),
      format("A2 shown {0}, the operator chose a node with {1}", shown, log[n]);
    Conclusive(log[n]);
  }

  // The record is gone. Steps 1 and 2 of that section, and the run ends: every node that may
  // be chosen is looked at. The data of `gone` is lost now, 3 for none.
  fun RecordLost(gone: int, there: bool) {
    var n: int; var o: int;
    over = true;
    OpenWithoutStore(there);
    if (gone < c.nodes) { has[gone] = false; }
    if (c.changes > 0) { ChooseWithLists(); return; }
    if (Is(LostLongest)) {
      while (n < 3) { if (sizeof(log[n]) > sizeof(log[o])) { o = n; } n = n + 1; }
      Chosen(o);
      return;
    }
    if (Is(LostRunning)) { Chosen(decided - 1); return; }
    gone = WithoutData();
    foreach (n in BestMajorities(gone)) {
      // > [cluster] "Choose the longest log of that majority. Any acknowledged commit is on a majority, which shares a node with this one."
      // Both nodes of the majority are looked at; with one node away, the longest holds every
      // acknowledged commit.
      o = Next(n);
      if (Is(LostShorter) && gone < 3) { if (sizeof(log[n]) < sizeof(log[o])) { Chosen(n); } else { Chosen(o); } return; }
      if (gone == 3 || sizeof(log[n]) >= sizeof(log[o])) { Chosen(n); }
      if (gone == 3 || sizeof(log[o]) >= sizeof(log[n])) { Chosen(o); }
      if (sizeof(acked) > 1 && gone < 3) { Reach(RcLostOneGone); }
      if (gone == 3) { LookLostForked(); }
    }
  }

  // > [cluster] "Stop every node and every controller. Inspect each node's directory offline (reading its durable_sequence() and markers(), completing any pending .copy-ready swap first)."
  // there: a write that threw on a leader is in its file.
  fun OpenWithoutStore(there: bool) {
    var n: int; var i: int;
    while (n < c.nodes) {
      if (there && n in hidden) { i = 0; while (i < sizeof(hidden[n])) { log[n] += (sizeof(log[n]), hidden[n][i]); i = i + 1; } }
      if (n in copy && !Is(LostCopyLeft)) {
        if (c.names && copy[n].complete) { PutInPlace(n); } else { copy -= (n); }
      }
      n = n + 1;
    }
    hidden = default(map[int, seq[int]]);
  }

  // The node without data, 3 for none, 4 for more than one.
  fun WithoutData(): int {
    var n: int; var gone: int;
    gone = 3;
    while (n < 3) {
      if (!has[n]) { if (gone < 3) { return 4; } gone = n; }
      n = n + 1;
    }
    return gone;
  }

  // > [cluster] "For each majority of the member list, find how far all its logs agree, and take the majority where that is the furthest."
  // The majorities are the pairs n, Next(n). If a minority has no data, it is still safe
  // when all the others are on one history; if they differ the operator may lose commits,
  // and the model stops.
  fun BestMajorities(gone: int): seq[int] {
    var r: seq[int]; var n: int; var most: int; var past: int;
    if (gone == 4) { return r; }
    if (Is(LostPastMarker)) { past = 1; }
    if (gone < 3) {
      n = Next(gone);
      if (Is(LostWithoutOne) || Is(LostRedoAsGone)
          || Agree(log[n], log[Next(n)], past) == Min(sizeof(log[n]), sizeof(log[Next(n)]))) { r += (0, n); }
      return r;
    }
    while (n < 3) { most = Max(most, Agree(log[n], log[Next(n)], past)); n = n + 1; }
    n = 0;
    while (n < 3) {
      if (Agree(log[n], log[Next(n)], past) == most || Is(LostAnyMajority)) { r += (sizeof(r), n); }
      n = n + 1;
    }
    return r;
  }

  fun Next(n: int): int { if (n == 2) { return 0; } return n + 1; }

  // The same with a list that was changed: ListsToTry() has the one he goes by.
  fun ChooseWithLists() {
    var m: seq[int]; var n: int;
    foreach (m in BestGroups()) {
      // > [cluster] "Choose the longest log of that majority."
      // The variants look at that one only, and so does the operator if a node has no data.
      // Any other node of it has every acknowledged commit, too.
      if (!SomeWithoutData(ListsToTry()) && !Is(LostLastList) && !Is(LostListBefore) && !Is(LostOlderList)) {
        foreach (n in m) { Chosen(n); }
      }
      foreach (n in LongestOf(m)) { Chosen(n); }
      if (sizeof(acked) > 1 && SomeWithoutData(ListsToTry())) { Reach(RcLostOneGone); }
    }
  }

  // The majorities whose logs are the same the furthest, or all that have data if some node
  // has none. Nothing if he may lose commits.
  fun BestGroups(): seq[seq[int]] {
    var lists: seq[seq[bool]]; var l: seq[bool]; var majorities: seq[seq[int]]; var m: seq[int];
    var r: seq[seq[int]]; var most: int;
    lists = ListsToTry();
    if (SomeWithoutData(lists)) { return ThoseWithData(lists); }
    foreach (l in lists) { foreach (m in Majorities(l)) { majorities += (sizeof(majorities), m); } }
    foreach (m in majorities) { most = Max(most, AgreeAll(m)); }
    foreach (m in majorities) { if (AgreeAll(m) == most) { r += (sizeof(r), m); } }
    return r;
  }

  fun SomeWithoutData(lists: seq[seq[bool]]): bool {
    var l: seq[bool]; var n: int;
    foreach (l in lists) {
      n = 0;
      while (n < c.nodes) { if (l[n] && !has[n]) { return true; } n = n + 1; }
    }
    return false;
  }

  // > [cluster] "Choose the longest log of that majority."
  // It may be that of a node which was just removed. Of equal ones the operator may take any.
  fun LongestOf(m: seq[int]): seq[int] {
    var r: seq[int]; var listed: seq[int]; var n: int; var most: int;
    foreach (n in m) { if (In(LastList(), n)) { listed += (sizeof(listed), n); } }
    if (Is(LostRemovedIgnored) && sizeof(listed) > 0) { m = listed; }
    foreach (n in m) { most = Max(most, sizeof(log[n])); }
    foreach (n in m) { if (sizeof(log[n]) == most) { r += (sizeof(r), n); } }
    return r;
  }

  fun LastList(): seq[bool] {
    if (!c.told) { return members; }
    if (sizeof(wanted) > 0) { return wanted; }
    return noted;
  }

  // > [cluster] "of the list after the last Done change and the list asked for since (or previous if none was asked for), take the one with an odd number of nodes."
  fun ListsToTry(): seq[seq[bool]] {
    var r: seq[seq[bool]];
    if (c.told) { r += (0, NotedList()); return r; }
    if (Is(LostOlderList)) { r += (0, FirstList()); return r; }
    if (Is(LostListBefore) && sizeof(earlier) > 0) { r += (0, earlier); return r; }
    if (sizeof(earlier) == 0 || Is(LostLastList) || Odd(members) || (Is(LostSettledList) && settled)) {
      r += (0, members);
      return r;
    }
    r += (0, earlier);
    return r;
  }

  // > [cluster] "of the list after the last Done change and the list asked for since (or previous if none was asked for), take the one with an odd number of nodes."
  // If the list was never changed, it is that one list, odd or even.
  fun NotedList(): seq[bool] {
    var other: seq[bool];
    other = notedBefore;
    if (sizeof(wanted) > 0) { other = wanted; }
    if (sizeof(other) == 0 || Odd(noted)) { return noted; }
    return other;
  }

  fun Odd(l: seq[bool]): bool {
    var m: bool; var k: int;
    foreach (m in l) { if (m) { k = k + 1; } }
    return k / 2 * 2 != k;
  }

  // If a minority has no data, it is still safe when all the others are on one history: the
  // longest of them holds every acknowledged commit.
  fun ThoseWithData(lists: seq[seq[bool]]): seq[seq[int]] {
    var l: seq[bool]; var n: int; var o: int; var have: int; var some: seq[int]; var r: seq[seq[int]];
    foreach (l in lists) {
      n = 0; have = 0;
      while (n < c.nodes) {
        if (l[n] && has[n]) { have = have + 1; if (!(n in some)) { some += (sizeof(some), n); } }
        n = n + 1;
      }
      if (have < MajorityOf(l)) { return r; }
    }
    foreach (n in some) {
      foreach (o in some) { if (Agree(log[n], log[o], 0) != Min(sizeof(log[n]), sizeof(log[o]))) { return r; } }
    }
    r += (0, some);
    return r;
  }

  // > [cluster] "find how far all its logs agree"
  fun AgreeAll(m: seq[int]): int {
    var n: int; var o: int; var r: int;
    r = 99;
    foreach (n in m) { foreach (o in m) { if (n <= o) { r = Min(r, Agree(log[n], log[o], 0)); } } }
    return r;
  }

  // Every smallest majority of a list.
  fun Majorities(l: seq[bool]): seq[seq[int]] {
    var r: seq[seq[int]]; var next: seq[seq[int]]; var m: seq[int]; var one: seq[int]; var n: int; var need: int;
    need = MajorityOf(l);
    r += (0, one);
    while (n < c.nodes) {
      next = r;
      foreach (m in r) {
        if (l[n] && sizeof(m) < need) { one = m; one += (sizeof(one), n); next += (sizeof(next), one); }
      }
      r = next;
      n = n + 1;
    }
    next = default(seq[seq[int]]);
    foreach (m in r) { if (sizeof(m) == need) { next += (sizeof(next), m); } }
    return next;
  }

  // > [cluster] "Choose the longest log of that majority."
  // The record is lost, choose that log and go on with that node. The run goes on.
  fun StartAgain(behind: int, there: bool) {
    var n: int; var m: int; var best: seq[int];
    // > [cluster] "If that does not happen, or you cannot tell, stop every node and choose again at step 2."
    if (startedAgain) { Reach(RcRedone); redone = true; }
    startedAgain = true;
    OpenWithoutStore(there);
    missed = 0;
    if (c.missed && behind < c.nodes) { missed = behind + 1; }
    if (c.olds && (c.rest || redone) && !(redone && Is(LostRedoAsGone)) && BeginByRank(behind)) { return; }
    if (c.changes > 0) { StartWithList(behind); return; }
    best = BestMajorities(NotRead());
    if (sizeof(best) == 0) { over = true; return; }
    n = best[Pick(sizeof(best))];
    m = n;
    if (sizeof(log[Next(n)]) > sizeof(log[n])) { m = Next(n); }
    if (sizeof(log[Next(n)]) == sizeof(log[n]) && OneOf(2) == 1) { m = Next(n); }
    Chosen(m);
    if (c.unfit && WithoutData() == 3 && OneOf(2) == 1) { m = CannotLead(m, n); }
    if (over) { return; }
    StartWith(m, behind);
  }

  // > [cluster] "If there is a record and some log left has a marker that it holds, take the best log of its members by Which log is the best."
  // It may be the record that the operator made. False if no log has such a marker.
  fun BeginByRank(behind: int): bool {
    var n: int; var most: int; var best: seq[int];
    known = registered;
    while (n < c.nodes) { if (has[n] && In(members, n) && n + 1 != missed) { most = Max(most, Rank(log[n])); } n = n + 1; }
    if (c.rest && !OnSomeDisk()) { over = true; return true; }
    if (most < 100 && !c.rest) { return false; }
    n = 0;
    while (n < c.nodes) { if (has[n] && In(members, n) && n + 1 != missed && Rank(log[n]) == most) { best += (sizeof(best), n); } n = n + 1; }
    if (sizeof(best) == 0) { over = true; return true; }
    n = best[Pick(sizeof(best))];
    Chosen(n);
    if (c.unfit && redone && OneOf(2) == 1) {
      n = NextBest(n);
      if (n < 0) { over = true; return true; }
      Chosen(n);
    }
    StartWith(n, behind);
    return true;
  }

  // > [cluster] "If it opens but cannot lead, take the best of the others if a majority has data without it."
  // Of three nodes that is both others. -1 if he may lose commits.
  fun NextBest(x: int): int {
    var y: int; var z: int; var n: int; var most: int; var r: seq[int];
    y = Next(x); z = Next(y);
    if (!has[y] || !has[z]) { return -1; }
    // > [cluster] "If none of those has a marker that the record holds, they all rank the same: choose in the second way."
    if (Max(Rank(log[y]), Rank(log[z])) < 100 && !Is(LostNextByRank)) {
      foreach (n in BestMajorities(3)) {
        // > [cluster] "Its own log still counts to find the majority, also with a new marker at its end."
        most = 0;
        if (n != x) { most = sizeof(log[n]); }
        if (Next(n) != x) { most = Max(most, sizeof(log[Next(n)])); }
        if (n != x && sizeof(log[n]) == most) { r += (sizeof(r), n); }
        if (Next(n) != x && sizeof(log[Next(n)]) == most) { r += (sizeof(r), Next(n)); }
      }
      return r[Pick(sizeof(r))];
    }
    if (Rank(log[y]) > Rank(log[z])) { return y; }
    if (Rank(log[z]) > Rank(log[y]) || OneOf(2) == 1) { return z; }
    return y;
  }

  // The node whose log the operator does not know: it has no data, or he could not stop it. As
  // WithoutData().
  fun NotRead(): int {
    if (missed == 0 || WithoutData() == missed - 1) { return WithoutData(); }
    if (WithoutData() == 3) { return missed - 1; }
    return 4;
  }

  // > [cluster] "Create a fresh record with Node::make_record(store, leader, members, {.first_term = t, .first_node_number = n}) naming the chosen node as leader and the member list used in step 2."
  // With c.olds that is done in ListOfRecord(). Else he starts with the last list, or with c.other
  // with any list, and a node that it adds begins with an empty directory. The text has no such
  // step, and leaves another list for later.
  fun StartWithList(late: int) {
    var m: int; var n: int; var gone: int; var g: seq[int]; var best: seq[int]; var last: seq[bool]; var left: int;
    foreach (g in BestGroups()) {
      foreach (n in LongestOf(g)) { if (!(n in best)) { best += (sizeof(best), n); } }
    }
    while (c.olds && n < c.nodes) { if (members[n] && !has[n]) { gone = gone + 1; } n = n + 1; }
    assert gone <= losses,
      format("A1 {0} disks are lost, and {1} members have no data: the operator emptied one too early", losses, gone);
    if (sizeof(best) == 0) { over = true; return; }
    m = best[Pick(sizeof(best))];
    Chosen(m);
    if (c.olds) { ListOfRecord(m); StartWith(m, c.nodes); return; }
    last = members;
    if (!last[m]) { LookRemovedChosen(); }
    members[m] = true;
    n = 0;
    while (n < c.nodes) {
      if (n != m && c.other) { members[n] = OneOf(2) == 1; }
      if (n != m && members[n]) {
        left = left + 1;
        if (!last[n]) { Empty(n); }
      }
      n = n + 1;
    }
    if (Is(LostChosenLeftOut) && left > 0) { members[m] = false; }
    // A majority must have reached the chosen leader before starting failover again.
    if (left < MajorityOf(members)) { late = c.nodes; }
    StartWith(m, late);
  }

  // The new record has the list that he went by. Only the first time: the record has one list then.
  // > [cluster] "A node that is on only one of those two lists, and is not the chosen leader, is not started yet."
  // > [cluster] "If recovery begins again before that, its log counts like any other, and it is still held back unless it is chosen."
  fun ListOfRecord(m: int) {
    var n: int; var l: seq[bool]; var other: seq[bool];
    if (heldBack == m + 1) { heldBack = 0; }
    if (redone || sizeof(earlier) == 0) { return; }
    l = ListsToTry()[0];
    if (Odd(members)) { other = earlier; } else { other = members; }
    members = l;
    while (n < c.nodes) {
      if (l[n] && !other[n] && n != m) {
        Reach(RcHeldBack);
        if (Is(LostOneListEmptied)) { Empty(n); }
        else if (!Is(LostOneListStarts)) { heldBack = n + 1; }
      }
      n = n + 1;
    }
  }

  // > [cluster] "Once the chosen leader's marker is committed (step 5), empty that directory and start the node"
  fun StartControllers() {
    gated = false; over = c.rest;   // the rows of five end there
    if (heldBack > 0) { Empty(heldBack - 1); Open(heldBack - 1, false); heldBack = 0; }
  }

  fun LookRemovedChosen() {
    var n: int;
    while (n < c.nodes) { if (members[n] && has[n] && IsPrefix(acked, log[n])) { return; } n = n + 1; }
    Reach(RcRemovedChosen);
  }

  // > [cluster] "If the chosen node opens but cannot lead, and no member's log is missing, take the longest log among the other nodes of that same majority."
  // The model does not ask why the promoted node is given up. Of three nodes there is one,
  // n or the next. The chosen node m has a marker more if it was promoted or crashed after
  // writing its marker.
  fun CannotLead(m: int, n: int): int {
    var o: int; var away: int;
    o = n;
    if (m == n) { o = Next(n); }
    away = 3 - m - o;
    if (Is(LostNextHighest) && (sizeof(log[away]) > sizeof(log[o])
        || (sizeof(log[away]) == sizeof(log[o]) && OneOf(2) == 1))) { o = away; }
    if (OneOf(2) == 1) {
      AppendMarker(m);
      if (Is(LostByList)) { o = BestByList(m); }
    }
    if (o < 0) { over = true; return m; }
    Chosen(o);
    return o;
  }

  // LostByList: re-evaluate the majority on the chosen list.
  // The list is what the promotion of m returned: the markers of its log. The highest
  // position among the other nodes that count, or -1: the operator knows then that
  // only abandoned histories are left.
  fun BestByList(m: int): int {
    var n: int; var best: int;
    best = -1;
    while (n < 3) {
      if (n != m && Counts(log[n], log[m]) && (best < 0 || sizeof(log[n]) > sizeof(log[best]))) { best = n; }
      n = n + 1;
    }
    return best;
  }

  // Check whether each node's markers agree with the candidate leader's marker list. A node
  // with another marker does not count; one ending before it counts if its marker matches the
  // last marker at or below its position.
  fun Counts(l: seq[int], list: seq[int]): bool {
    var p: int;
    while (p < Min(sizeof(l), sizeof(list))) {
      p = p + 1;
      if (list[p - 1] < 0 && MarkerAt(l, p) != list[p - 1]) { return false; }
    }
    return MarkerAt(l, sizeof(l)) == MarkerAt(list, p);
  }

  // > [cluster] *Starting a cluster*
  // Promote m, let the others follow it, and start with a new record. `behind`: a node that
  // has not reached m by then, c.nodes for none.
  fun StartWith(m: int, behind: int) {
    var n: int; var before: seq[seq[int]]; var onAll: bool;
    // > [cluster] "Every other member keeps its directory until the node has rewound it, or replaced it with a copy from the chosen leader"
    if (c.olds) { NewRecord(m); return; }
    // Starting the chosen node as leader writes the marker that starts its history.
    // No term will know this marker.
    AppendMarker(m);
    before = log;
    onAll = Holding(-1) == Holding(-2) && Holding(-2) > 2;
    while (n < c.nodes) {
      if (n != m && In(members, n) && !(has[n] && OnHistory(log[n], log[m]))) {
        // > [cluster] "Do not empty a member's directory by hand: it may hold the only other copy of a commit."
        // Here he does it for one node after the other, which is as good. c.olds: as in the text.
        Empty(n);
        assert !onAll || Holding(m) > 0,
          format("A1 {0} was on every node, and is on the chosen one alone", acked);
      }
      if (n != m && In(members, n) && !Is(LostEmptiedAtOnce)) { Reached(n, m); }
      n = n + 1;
    }
    // Wait until every member has reached the chosen leader, copying any forked node from an
    // empty directory.
    if (behind < c.nodes && behind != m && In(members, behind)) {
      Empty(behind);
      if (Is(LostBehind)) { log[behind] = before[behind]; has[behind] = true; }
    }
    if (Is(LostChooserRuns)) { oldTerm = recTerm; oldRegistered = registered; }
    NewRecord(m);
  }

  // The members but m whose log has every acknowledged commit. For -2, all members.
  fun Holding(m: int): int {
    var n: int; var r: int;
    while (n < c.nodes) {
      if (n != m && In(members, n) && (m == -2 || IsPrefix(acked, log[n]))) { r = r + 1; }
      n = n + 1;
    }
    return r;
  }

  fun Reached(n: int, m: int) {
    log[n] = log[m];
    dropped[n] = Max(dropped[n], dropped[m]);
    vfloor[n] = Max(vfloor[n], vfloor[m]);
    has[n] = true;
  }

  // > [cluster] "Both lists must be logged by the operator/controller, and a next change is requested only after Done."
  // The opposite call may be made at any time, since the two lists stay the same. Any leader
  // does what the operator wants: the operator calls again after another one takes over.
  fun CallSteps() {
    var n: int; var x: int;
    x = LeaderOf(recTerm);
    while (n < c.nodes) {
      if (sizeof(wanted) == 0 && calls < c.changes && x >= 0 && n != x) { Can(kCall, n, 0); }
      if (sizeof(wanted) > 0 && !undoing && x >= 0 && n != x && wanted[n] != noted[n]) { Can(kUndo, 0, 0); }
      n = n + 1;
    }
    n = 0;
    while (n < c.nodes && sizeof(wanted) > 0) {
      if (AnswersDone(n)) { Can(kDone, n, 0); return; }
      n = n + 1;
    }
  }

  fun CallFor(n: int) {
    calls = calls + 1;
    wanted = noted;
    wanted[n] = !wanted[n];
  }

  // Whether the operator wants the record to have n, or not to have it, and it is not so.
  fun Wants(n: int): bool {
    if (!c.told) { return true; }
    return sizeof(wanted) > 0 && AskedFor()[n] != members[n];
  }

  fun AskedFor(): seq[bool] { if (undoing) { return noted; } return wanted; }

  // > [cluster] "Answer Done when the leader counts on the new list and a majority of that list holds its marker and everything up to its committed position."
  // > [cluster] "Wait for any previous change."
  // So after the opposite call no swap is open, and if the node was being added, the leader
  // has forgotten it.
  fun AnswersDone(x: int): bool {
    if (role[x] != Leading || x in hidden || ListOf(x) != AskedFor()) { return false; }
    if (undoing && (leads[x] != recTerm || x in behind || sizeof(changing) > 0 || sizeof(joining) > 0)) { return false; }
    return Is(DoneAtOnce) || MayCount(x);
  }

  // After the opposite call, the two lists stay the same.
  fun IsDone() {
    if (undoing) { LookUndone(); notedBefore = wanted; }
    else { notedBefore = noted; noted = wanted; }
    wanted = default(seq[bool]);
    undoing = false;
  }

  fun LookUndone() {
    var n: int;
    while (n < c.nodes) {
      if (wanted[n] && !noted[n]) { Reach(RcUndone); }
      if (noted[n] && !wanted[n] && changes > 1) { Reach(RcUndoneRemoval); }
      n = n + 1;
    }
  }

  // LostChooserRuns: the chooser has read the old record, and swaps in the next term of
  // it. The new record is at the same version, in a store that gives one again.
  fun OldChooser() {
    ghost = -1;
    recTerm = oldTerm + 1;
    named = default(map[int, int]);
    registered = oldRegistered; known = registered; inFlight = default(map[int, int]);
    promises = default(map[int, bool]);
  }

  // > [cluster] "The cluster stops if no leader can be elected because the record is gone, or no majority of the members still has its data. Recovery requires the operator:"
  // The operator may think that there is no leader.
  fun DisksLostSteps() {
    var n: int;
    if (Is(DisksLostRunning)) {
      if (decided > 0 && has[decided - 1]) { Can(kDisksLost, decided - 1, 0); }
      while (n < 3 && decided == 0) {
        if (has[n] && !has[Next(n)] && !has[Next(Next(n))]) { Can(kReadLogs, n, 0); }
        n = n + 1;
      }
    } else if (WithoutData() == 4) { Can(kDisksLost, 0, 0); }
  }

  // A majority of more than three disks is lost, and several logs are left. The run ends there.
  // > [cluster] "If there is a record and some log left has a marker that it holds, take the best log of its members by Which log is the best."
  fun RankWhatIsLeft() {
    var n: int; var most: int; var held: bool;
    over = true;
    known = registered;
    held = OnSomeDisk();
    while (n < c.nodes) { if (has[n]) { most = Max(most, Rank(log[n])); } n = n + 1; }
    n = 0;
    while (n < c.nodes) {
      assert !held || !has[n] || Rank(log[n]) < most || IsPrefix(acked, log[n]),
        format("A1 acknowledged {0} is on a disk, and node {1} with {2} ranks highest", acked, n, log[n]);
      n = n + 1;
    }
    Reach(RcRankedRest);
  }

  fun MajorityOfDisksLost(): bool {
    var n: int; var gone: int;
    while (n < c.nodes) { if (!has[n]) { gone = gone + 1; } n = n + 1; }
    return gone > c.nodes / 2;
  }

  // The three steps of the section. A commit whose disks are all gone is lost. One that a disk
  // still has is not.
  fun DisksLost() {
    var n: int; var m: int; var held: bool;
    held = OnSomeDisk();
    while (n < 3) {
      if (Is(DisksLostCopyMissed) && !has[n]) { copy -= (n); }
      n = n + 1;
    }
    // > [cluster] "Inspect each node's directory offline (reading its durable_sequence() and markers(), completing any pending .copy-ready swap first)."
    OpenWithoutStore(sizeof(hidden) > 0 && OneOf(2) == 1);
    m = -1; n = 0;
    while (n < 3) { StepDown(n); if (has[n]) { m = n; } n = n + 1; }
    if (m < 0) { over = true; return; }
    if (decided > 0) { m = decided - 1; }
    else if (WithoutData() < 4) {
      // > [cluster] "If the record is intact and a majority has data after completing pending swaps, simply start the nodes and controller again."
      openedAgain = true;
      n = 0;
      while (n < 3) { Open(n, false); n = n + 1; }
      return;
    }
    // > [cluster] "take the best log of its members by Which log is the best."
    // Of three nodes only one is left.
    assert !held || IsPrefix(acked, log[m]),
      format("A1 acknowledged {0} is on a disk, the operator took a node with {1}", acked, log[m]);
    if (Is(DisksLostRunning)) { over = true; return; }
    StartWith(m, OneOf(4));
  }

  // Whether some directory, or complete copy, has every acknowledged commit.
  fun OnSomeDisk(): bool {
    var n: int;
    while (n < c.nodes) {
      if (has[n] && IsPrefix(acked, log[n])) { return true; }
      if (n in copy && copy[n].complete && !copy[n].undone && IsPrefix(acked, copy[n].entries)) { return true; }
      n = n + 1;
    }
    return false;
  }

  // RcLostForked, the case the section is for: a commit, a marker its term never
  // registered, and no two logs on one history.
  fun LookLostForked() {
    var n: int; var i: int; var odd: bool;
    if (c.deny != RcLostForked || sizeof(acked) < 2) { return; }
    while (n < 3) {
      i = Next(n);
      if (Agree(log[n], log[i], 0) == Min(sizeof(log[n]), sizeof(log[i]))) { return; }
      foreach (i in log[n]) { if (i < 0 && !(i in everRegistered)) { odd = true; } }
      n = n + 1;
    }
    if (odd) { Reach(RcLostForked); }
  }

  // =========================================================================
  // > [cluster] *What a read shows*
  // =========================================================================

  // > [cluster] "A node takes a snapshot on open, resume, directory swap, at every commit-unit boundary above committed during ingest(), and (on the leader) after its marker and after each write."
  fun SnapshotAt(n: int, len: int) {
    var s: seq[int];
    if (!c.reads || !has[n]) { return; }
    s = First(log[n], len);
    if (sizeof(snaps[n]) > 0 && snaps[n][sizeof(snaps[n]) - 1] == s) { return; }
    snaps[n] += (sizeof(snaps[n]), s);
  }

  fun Snapshot(n: int) { SnapshotAt(n, sizeof(log[n])); }

  // Whether the committed position p shows anything new on n.
  fun CanLearn(n: int, p: int): bool {
    var s: seq[int];
    if (Is(ShowBelowRecovered)) { return Min(p, sizeof(log[n])) > shows[n]; }
    foreach (s in snaps[n]) { if (sizeof(s) <= p && sizeof(s) > shows[n]) { return true; } }
    return false;
  }

  // > [cluster] "snapshot() returns the newest snapshot the node has taken at or below the committed position."
  // > [cluster] "Snapshots strictly below the newest committed snapshot are dropped immediately as committed advances."
  fun Learn(n: int, p: int) {
    var s: seq[int]; var best: seq[int]; var rest: seq[seq[int]];
    if (!c.reads || !CanLearn(n, p)) { return; }
    if (Is(ShowBelowRecovered)) { Show(n, First(log[n], Min(p, sizeof(log[n])))); return; }
    foreach (s in snaps[n]) {
      if (sizeof(s) <= p && sizeof(s) >= sizeof(best)) { best = s; }
      if (sizeof(s) > p) { rest += (sizeof(rest), s); }
    }
    snaps[n] = rest;
    Show(n, best);
  }

  // Readers on n see s from now on.
  fun Show(n: int, s: seq[int]) {
    var l: seq[int]; var p: int;
    if (!c.reads) { return; }
    p = sizeof(s);
    assert p >= seen[n], "A2 a node went back";
    shows[n] = p;
    seen[n] = p;
    l = Commits(s, p);
    assert OneLine(l, acked), format("A2 node {0} shows {1}, acknowledged {2}", n, l, acked);
    LookAtBase(l, false);
    if (sizeof(l) > Max(sizeof(acked), sizeof(shown))) { shown = l; }
    // > [cluster] "After an Unknown carrying at, wait(at, timeout, Ack::Majority) settles it: Reached means committed, OtherHistory means abandoned and never committed."
    if (plan.at == Applied && p >= plan.position) {
      if (MarkerAt(s, plan.position) == plan.marker) {
        assert s[plan.position - 1] == 100, "A4 Reached, and the write is not there";
      } else {
        Reach(RcOtherHistory);
        verdict = 1;
      }
    }
    Conclusive(l);
  }

  // =========================================================================
  // > [cluster] *Vacuum under failover*
  // =========================================================================

  // > [cluster] "On the leader: the lowest position the other members have reported in this term in accepted pulls. A member that has not reported in this term counts as 0."
  // > [cluster] "On followers: the highest vacuum bound any leader has sent since start, 0 before the first reply and 0 again after a rewind or directory swap."
  // > [cluster] "A node being added counts too, at 0 until the leader has given it a copy begun after add_member, then at the end of that copy, and then at what it reports in accepted pulls."
  // A leader that is the only member, and adds nobody, waits for nobody.
  fun RetainAfter(n: int): int {
    var i: int; var lo: int; var hi: int; var heard: int;
    if (c.vacuums == 0) { return 0; }
    if (role[n] != Leading) {
      if (Is(RetainUnbounded) && bound[n] == 0) { return sizeof(log[n]); }
      return bound[n];
    }
    lo = 99; heard = 99;
    while (i < c.nodes) {
      if (i != n && In(ListOf(n), i)) {
        lo = Min(lo, reported[n][i]);
        hi = Max(hi, reported[n][i]);
        if (reported[n][i] > 0) { heard = Min(heard, reported[n][i]); }
      } else if (Of(i, n) in joining && joining[Of(i, n)] > 0 && !Is(JoinerUnbounded)) {
        lo = Min(lo, Max(joining[Of(i, n)], reported[n][i]));
      }
      i = i + 1;
    }
    if (lo == 99) { return sizeof(log[n]); }   // it is the only member
    if (Is(RetainMajority)) { return hi; }
    if (Is(RetainHeard)) { if (heard == 99) { return 0; } return heard; }
    return lo;
  }

  fun CanVacuum(n: int): bool {
    if (Is(RewindPastVacuum)) { return sizeof(log[n]) > dropped[n]; }
    if (c.reads) {
      if (shows[n] <= 0) { return false; }
      if (Is(VacuumUnclamped)) { return RetainAfter(n) > dropped[n]; }
      return Min(RetainAfter(n), shows[n]) > dropped[n] || shows[n] > vfloor[n];
    }
    return RetainAfter(n) > dropped[n];
  }

  fun Vacuum(n: int) {
    var r: int;
    vacuums = vacuums + 1;
    if (Is(RewindPastVacuum)) {
      dropped[n] = sizeof(log[n]);
      vfloor[n] = sizeof(log[n]);
    } else if (c.reads) {
      r = RetainAfter(n);
      if (Is(VacuumUnclamped)) {
        dropped[n] = Max(dropped[n], r);
        vfloor[n] = Max(vfloor[n], shows[n]);
        if (r > shows[n]) { unclampedDrop[n] = true; }
      } else {
        dropped[n] = Max(dropped[n], Min(r, shows[n]));
        vfloor[n] = Max(vfloor[n], shows[n]);
      }
    } else {
      dropped[n] = RetainAfter(n);
      vfloor[n] = dropped[n];
    }
  }

  // =========================================================================
  // The failures end. From the state reached so far: nothing more fails, node
  // `away` stays away (3: none), every message in flight is lost, and every step is
  // taken in turn. The run ends with a commit, or with catch_up() on every node.
  // =========================================================================

  fun EndSteps() {
    var n: int;
    while (n <= c.nodes) {
      // StartAlone: with all nodes up, once its first leader has led.
      if (c.goesOn && (!Is(StartAlone) || (n == c.nodes && recTerm in values(registered)))) { Can(kGoOn, n, 0); }
      if (c.goesOn && c.losses > 0 && LeaderOf(recTerm) >= 0 && LeaderOf(recTerm) != n) { Can(kGoOnUnheard, n, 0); }
      if (c.idle) { Can(kGoIdle, n, 0); }
      if (c.hand && n < c.nodes && LeaderOf(recTerm) >= 0 && n != LeaderOf(recTerm) && has[n]) { Can(kGoHandOver, n, LeaderOf(recTerm)); }
      if (c.gone && n < c.nodes && role[n] == Leading && leads[n] == recTerm && !(n in hidden)) { Can(kGoAlone, n, 0); }
      n = n + 1;
    }
  }

  // It can never lead again: its disk is full for good, or a plan that it took in an earlier term
  // hangs, for ever.
  fun NeverAgain(n: int): bool { return (n in hidden && c.full) || Hangs(n); }

  fun Hangs(n: int): bool { return HasTaken(n) && !(role[n] == Leading && leads[n] == recTerm); }

  // Whether a majority of the members is up with their data and a healthy engine, or a
  // healthy leader and nodes without data, which it copies: without them nothing is promised.
  fun MajorityUp(away: int): bool {
    var n: int; var up: int; var well: int; var x: int;
    over = true;
    changing = default(map[int, bool]);
    pulls = default(map[int, tPull]);
    slices = default(map[int, tSlice]);
    q = NobodyAsks();
    while (n < c.nodes) {
      if (n != away && !NeverAgain(n) && In(members, n)) { well = well + 1; }
      // A disk that was lost and not copied yet is not part of the majority.
      if (n != away && !NeverAgain(n) && In(members, n) && (has[n] || (c.losses == 0 && c.fresh != 2))) { up = up + 1; }
      n = n + 1;
    }
    x = LeaderOf(recTerm);
    return up >= MajorityOf(members) || (well >= MajorityOf(members) && x >= 0 && x != away && !(x in hidden));
  }

  // > [cluster] "If the engine fails on a follower, the node calls resume() automatically (retrying until healthy)"
  fun ResumeAll(away: int) {
    var n: int;
    if (c.full || Is(ResumeByHand)) { return; }
    while (n < c.nodes) {
      if (n != away && n in hidden) { Resume(n, OneOf(sizeof(hidden[n]) + 1)); }
      n = n + 1;
    }
  }

  // The leader is there, and no member hears it. The controller raises the term once
  // a majority with data reports it cannot reach the leader (nodes without data do not vote).
  fun LeaderUnheard(away: int) {
    var x: int; var n: int; var tell: int;
    x = LeaderOf(recTerm);
    while (n < c.nodes) {
      if (n != x && n != away && In(members, n)) {
        if (has[n] && !(n in hidden)) { tell = tell + 1; } else { Reach(RcCannotTell); }
      }
      n = n + 1;
    }
    if (tell >= MajorityOf(members)) { Raise(); }
  }

  // The leader there is, or one that is chosen now. One that counts on the list before may
  // wait for a node that was removed, though a majority of the members is up:
  // > [cluster] "A leader reads the record every poll_interval"
  fun LeaderNow(away: int): int {
    var x: int;
    x = LeaderOf(recTerm);
    if (x < 0 || x == away) { x = Elect(away); }
    assert x >= 0, format("A5 no leader, node {0} is away", away);
    if (x in behind && !Is(ReadsOnce)) { ReadList(x); }
    return x;
  }

  // > [cluster] *Choosing a leader and externalized liveness* *Becoming the leader*
  // > [cluster] "Do not raise a term that already has no leader; resume collecting promises for it instead."
  // The chooser hears every node that is up. A node that is named and cannot promote (e.g. a
  // plan hangs at step 1 of Becoming the leader) reports that health status to probes so the
  // controller applies cooldowns and chooses another candidate.
  fun Elect(away: int): int {
    var n: int; var x: int; var rounds: int; var waits: set[int];
    while (rounds < 3 * c.nodes) {
      if (recTerm in named) { Raise(); }
      n = 0;
      while (n < c.nodes) { if (n != away && In(members, n)) { PromiseTerm(n); } n = n + 1; }
      x = BestToName(away, waits);
      if (x < 0) { return -1; }
      Name(x);
      if (!(x in hidden) && !Hangs(x) && !HasQuit(x, recTerm)) {
        Promote(x, recTerm);
        Register(x);
        return x;
      }
      if (Hangs(x)) { waits += (x); }
      if (!SomebodyElse(x, away)) { return -1; }
      rounds = rounds + 1;
    }
    return -1;
  }

  // Prefers a healthy eligible candidate; when every eligible candidate says it
  // cannot lead, approximates local controller cooldowns with deterministic
  // term-modulo rotation turn[recTerm % sizeof(turn)]. -1 if none ranks as high
  // as a majority.
  fun BestToName(away: int, waits: set[int]): int {
    var n: int; var best: int; var turn: seq[int];
    best = -1;
    while (n < c.nodes) {
      if (n != away && In(members, n) && has[n] && CanWin(n)) {
        turn += (sizeof(turn), n);
        if (!(SaysItCannot(n) || n in waits) || Is(NameSick)) {
          if (best < 0 || Rank(log[n]) > Rank(log[best])) { best = n; }
        }
      }
      n = n + 1;
    }
    if (best >= 0) { return best; }
    if (sizeof(turn) == 0 || Is(NeverNamesThem)) { return -1; }
    Reach(RcNamedInTurn);
    return turn[recTerm % sizeof(turn)];
  }

  // > [cluster] "local health (whether its engine is degraded, a promotion is still running, or disk is unhealthy)."
  // Also reports stepped-down / handing-over status so the controller picks another node.
  fun SaysItCannot(n: int): bool {
    return n in hidden || n in doubted || (handedTerm > 0 && recTerm == handedTerm + 1 && named[handedTerm] == n);
  }

  // > [cluster] "A node has data when its directory holds a complete database."
  // Another healthy member with data that may trigger election.
  fun SomebodyElse(x: int, away: int): bool {
    var n: int;
    while (n < c.nodes) {
      if (n != x && n != away && In(members, n) && has[n] && !(n in hidden)) { return true; }
      n = n + 1;
    }
    return false;
  }

  // Everything node n and the leader x do until n has the leader's log.
  fun CatchUp(n: int, x: int) {
    var steps: int;
    if (IsAbove(n)) { return; }
    if (term[n] < recTerm) { Adopt(n, recTerm); }
    LearnLeader(n, x);
    if (Is(CopyWaitsForEver) && Copying(n) && copy[n].from != x && !copy[n].complete) { return; }
    if (Copying(n)) { SwapIn(n); }
    if (!has[n] || !OnHistory(log[n], log[x])) {
      if (Is(StopForked)) { return; }
      FetchCopy(n, x);
      SwapIn(n);
    }
    Report(n);
    HearIfSent(n);
    while (HasNews(x, n) && steps <= sizeof(log[x]) + 1) {
      PullFrom(x, n, false);
      HearIfSent(n);
      steps = steps + 1;
    }
  }

  fun HearIfSent(n: int) { if (Of(n, recTerm) in pulls) { HearPull(recTerm, n); } }

  fun CatchUpAll(x: int, away: int) {
    var n: int;
    while (n < c.nodes) {
      if (n != away && n != x && !(n in hidden && c.idle) && In(members, n) && In(ListOf(x), n)) { CatchUp(n, x); }
      n = n + 1;
    }
  }

  // The leader x hands over to node n, and every node that has data is up.
  fun GoHandOver(n: int, x: int) {
    var i: int;
    over = true;
    slices = default(map[int, tSlice]);
    handing[x] = n;
    if (!Is(HandoverEarly)) { CatchUp(n, x); }
    if (!Is(HandoverEarly) && !Is(HandoverUncommitted)) {
      while (Committed(x) < sizeof(log[x])) { if (i != x) { CatchUp(i, x); } i = i + 1; }
    }
    assert MayRaise(x) || HasTaken(x), "A7 the leader waits, and every node has all that it has";
    RaiseToHandOver(x);
    i = 0;
    while (i < c.nodes) { if (has[i]) { PromiseTerm(i); } i = i + 1; }
    i = 0;
    while (i < c.nodes) {
      assert !has[i] || !CanWin(i) || IsPrefix(handed, log[i]),
        format("A7 the leader had {0}, and node {1} may lead with {2}", handed, i, log[i]);
      i = i + 1;
    }
  }

  // The controllers are not started, so the chosen leader has to lead. If it cannot, the
  // operator begins again.
  fun ChosenLeads(away: int): bool {
    var x: int;
    x = named[recTerm];
    if (x == away) { return false; }
    if (LeaderOf(recTerm) == x) { return true; }
    if (!MayPromote(x, recTerm)) { return false; }
    Promote(x, recTerm);
    Register(x);
    return true;
  }

  // A leader is chosen, and a commit is acknowledged.
  fun GoOn(away: int, unheard: bool) {
    var x: int;
    if (!MajorityUp(away)) { return; }
    ResumeAll(away);
    if (gated && !mayStart && !ChosenLeads(away)) { return; }
    if (unheard) { LeaderUnheard(away); }
    x = LeaderNow(away);
    CatchUpAll(x, away);
    log[x] += (sizeof(log[x]), 200);
    if (Alone(x)) { Acknowledge(x, sizeof(log[x])); }
    CatchUpAll(x, away);
    assert 200 in acked, format("A5 no commit, node {0} is away", away);
  }

  // > [cluster] "Several gone nodes are removed furthest-behind first."
  // In another order the liveness condition on the next list can answer NotYet. This works
  // even when no majority is left, if the leader still leads and had its marker on a majority
  // before. All but the leader x are gone, and it takes any order that the conditions allow.
  fun GoAlone(x: int) {
    var n: int; var left: seq[int];
    over = true;
    changing = default(map[int, bool]);
    if (x in behind) { ReadList(x); }
    // If the leader had not committed its marker on a majority before, NotYet does not end.
    if (!Is(ChangeByNextList) && !MayCount(x)) { return; }
    while (!Alone(x)) {
      left = Leaving(x);
      assert sizeof(left) > 0, format("A5 all but node {0} are gone, and none of {1} can be removed", x, members);
      assert Is(ChangeByNextList) || FurthestBehind(x) in left,
        format("A5 node {0} is furthest behind, and cannot be removed", FurthestBehind(x));
      n = left[OneOf(sizeof(left))];
      ChangeList(n, x);
    }
    log[x] += (sizeof(log[x]), 200);
    Acknowledge(x, sizeof(log[x]));
  }

  // The members that may be removed next.
  fun Leaving(x: int): seq[int] {
    var n: int; var r: seq[int];
    while (n < c.nodes) {
      if (n != x && members[n] && Holds(x, n) && HoldsNext(x, n)) { r += (sizeof(r), n); }
      n = n + 1;
    }
    return r;
  }

  fun FurthestBehind(x: int): int {
    var n: int; var least: int;
    least = -1;
    while (n < c.nodes) {
      if (n != x && members[n] && (least < 0 || reported[x][n] < reported[x][least])) { least = n; }
      n = n + 1;
    }
    return least;
  }

  // The same without another write. Pulls are answered only when they have news.
  fun GoIdle(away: int) {
    var n: int; var x: int; var p: int;
    if (!MajorityUp(away)) { return; }
    ResumeAll(away);
    x = LeaderNow(away);
    p = sizeof(log[x]);
    CatchUpAll(x, away); CatchUpAll(x, away); CatchUpAll(x, away); CatchUpAll(x, away);
    while (n < c.nodes) {
      if (n != away && !(n in hidden) && In(members, n)) {
        assert shows[n] >= p,
          format("A6 catch_up() needs {0}, node {1} shows {2} and hears nothing more", p, n, shows[n]);
        assert n == x || bound[n] >= RetainAfter(x),
          format("V2 the bound is {0}, node {1} has {2} and hears nothing more", RetainAfter(x), n, bound[n]);
        WaitIdle(n, x);
      }
      n = n + 1;
    }
  }

  // =========================================================================
  // For the checker only. Nothing below says anything about the protocol.
  // =========================================================================

  // By default the checker allows 250 options per choose and schedule (run.py raises it), so an option is taken
  // as a group of five and one of the group, and each is spread over several
  // statements. The term and the writes only grow.
  fun Pick(n: int): int {
    var group: int;
    if (n > 5) { group = Group((n + 4) / 5); }
    return group * 5 + OneOf(Min(5, n - group * 5));
  }

  fun Group(n: int): int {
    if (recTerm == 1) { return choose(n); }
    if (recTerm == 2) { return choose(n); }
    if (recTerm == 3) { return choose(n); }
    return choose(n);
  }

  fun OneOf(n: int): int {
    if (n == 1) { return 0; }
    if (writes == 0) {
      if (recTerm == 1) { return choose(n); }
      if (recTerm == 2) { return choose(n); }
      if (recTerm == 3) { return choose(n); }
      return choose(n);
    }
    if (writes == 1) {
      if (recTerm == 1) { return choose(n); }
      if (recTerm == 2) { return choose(n); }
      if (recTerm == 3) { return choose(n); }
      return choose(n);
    }
    if (recTerm == 1) { return choose(n); }
    if (recTerm == 2) { return choose(n); }
    if (recTerm == 3) { return choose(n); }
    return choose(n);
  }

  // All nodes run the same code, so two states that differ only in which node is
  // which have the same future. Fold keeps one of them, by a number made from each
  // node's state. Any choice is sound.
  fun Fold() {
    var i: int; var n: int;
    while (i < c.nodes - 1) {
      n = c.nodes - 2;
      while (n >= i) { if (Key(n) < Key(n + 1)) { Swap(n, n + 1); } n = n - 1; }
      i = i + 1;
    }
  }

  fun Key(n: int): int {
    var k: int; var i: int; var t: int; var m: int; var p: int;
    k = (role[n] to int) * 5 + term[n];
    k = k * 5 + tried[n];
    while (i < sizeof(log[n])) { k = k * 7 + log[n][i] - log[n][i] / 10 * 10; i = i + 1; }
    k = k * 7 + shows[n] * 3 + sizeof(snaps[n]);
    if (n in hidden) { k = k + 300000 + 20011 * sizeof(hidden[n]); }
    if (n in doubted) { k = k + 260003; }
    if (n in kept) { k = k + 90001 * kept[n]; }
    if (n in copy) { k = k + 500000; if (copy[n].complete) { k = k + 57000; } }
    foreach (m in keys(copy)) { if (copy[m].from == n) { k = k + 170021; } }
    if (q.at != NoQuestion && q.node == n) { k = k + 700000; }
    if (plan.at != NotSent && plan.node == n) { k = k + 900000; }
    if (plan.at == Hanging && plan.by == n) { k = k + 490019; }
    foreach (t in keys(named)) { if (named[t] == n) { k = k + 1000000 * t; } }
    if (n in q.confirmed) { k = k + 13007; }
    foreach (m in keys(pulls)) { if (NodeOf(m) == n) { k = k + 7001 * TermOf(m); } }
    foreach (m in keys(slices)) { if (NodeOf(m) == n) { k = k + 17011 * TermOf(m); } }
    foreach (p in keys(promises)) { if (NodeOf(p) == n) { k = k + 211 * RankOf(p); } }
    i = 0;
    while (i < c.nodes) { k = k + (reported[n][i] * 3 + reported[i][n] * 5) * 1117; i = i + 1; }
    if (c.changes > 0) { k = k + ListKey(n); }
    if (baseAt == Checked && baseBy == n) { k = k + 410009; }
    if (n in handing) { k = k + 530003; }
    foreach (m in keys(handing)) { if (handing[m] == n) { k = k + 610031; } }
    if (handedTerm > 0 && handedTo == n) { k = k + 830003; }
    foreach (m in keys(pullsAgain)) { if (NodeOf(m) == n) { k = k + 23003 * TermOf(m); } }
    foreach (m in keys(slicesAgain)) { if (NodeOf(m) == n) { k = k + 29009 * TermOf(m); } }
    foreach (m in keys(copiesAgain)) { if (NodeOf(m) == n) { k = k + 31013 * TermOf(m); } }
    if (unclampedDrop[n]) { k = k + 370003; }
    return k + carries[n] * 40009 + dropped[n] * 3001 + vfloor[n] * 7001 + bound[n] * 5003 + seen[n] * 9001;
  }

  fun ListKey(n: int): int {
    var k: int; var x: int;
    if (members[n]) { k = 3000017; }
    if (heldBack == n + 1) { k = k + 870011; }
    if (sizeof(earlier) > 0 && earlier[n]) { k = k + 190027; }
    if (n in stopped) { k = k + 370009; if (stopped[n]) { k = k + 140009; } }
    if (n in changing) { k = k + 710009; }
    if (n in behind) { k = k + 1300021; }
    foreach (x in keys(behind)) { if (behind[x][n]) { k = k + 170003; } }
    foreach (x in keys(joining)) { if (NodeOf(x) == n) { k = k + (joining[x] + 1) * 230003; } }
    if (n in answers) { k = k + 1700021; }
    foreach (x in keys(answers)) { if (answers[x][n]) { k = k + 270001; } }
    if (sizeof(noted) > 0 && noted[n]) { k = k + 330017; }
    if (sizeof(notedBefore) > 0 && notedBefore[n]) { k = k + 450001; }
    if (sizeof(wanted) > 0 && wanted[n]) { k = k + 570001; }
    return k;
  }

  fun Other(n: int, a: int, b: int): int {
    if (n == a) { return b; }
    if (n == b) { return a; }
    return n;
  }

  fun SwapInts(l: seq[int], a: int, b: int): seq[int] {
    var t: int;
    t = l[a]; l[a] = l[b]; l[b] = t;
    return l;
  }

  fun SwapBools(l: seq[bool], a: int, b: int): seq[bool] {
    var t: bool;
    if (sizeof(l) == 0) { return l; }
    t = l[a]; l[a] = l[b]; l[b] = t;
    return l;
  }

  fun SwapLists(a: int, b: int) {
    var k: int; var bs: map[int, seq[bool]]; var js: map[int, int];
    var st: map[int, bool]; var ch: map[int, bool];
    members = SwapBools(members, a, b);
    if (heldBack > 0) { heldBack = Other(heldBack - 1, a, b) + 1; }
    earlier = SwapBools(earlier, a, b);
    noted = SwapBools(noted, a, b);
    notedBefore = SwapBools(notedBefore, a, b);
    wanted = SwapBools(wanted, a, b);
    foreach (k in keys(behind)) { bs[Other(k, a, b)] = SwapBools(behind[k], a, b); }
    behind = bs;
    bs = default(map[int, seq[bool]]);
    foreach (k in keys(answers)) { bs[Other(k, a, b)] = SwapBools(answers[k], a, b); }
    answers = bs;
    foreach (k in keys(joining)) { js[Of(Other(NodeOf(k), a, b), Other(TermOf(k), a, b))] = joining[k]; }
    joining = js;
    foreach (k in keys(stopped)) { st[Other(k, a, b)] = stopped[k]; }
    stopped = st;
    foreach (k in keys(changing)) { ch[Other(k, a, b)] = true; }
    changing = ch;
  }

  fun SwapKeys(m: map[int, int], a: int, b: int): map[int, int] {
    var r: map[int, int]; var k: int;
    foreach (k in keys(m)) { r[Other(k, a, b)] = m[k]; }
    return r;
  }

  fun Swap(a: int, b: int) {
    var l: seq[int]; var f: bool; var r: tRole; var ss: seq[seq[int]]; var i: int;
    var k: int; var t: int; var p: int;
    var cs: map[int, tCopy]; var ps: map[int, tPull]; var sl: map[int, tSlice];
    var pr: map[int, bool]; var cf: map[int, bool];
    l = log[a]; log[a] = log[b]; log[b] = l;
    l = reported[a]; reported[a] = reported[b]; reported[b] = l;
    while (i < c.nodes) { reported[i] = SwapInts(reported[i], a, b); i = i + 1; }
    if (c.changes > 0) { SwapLists(a, b); }
    f = has[a]; has[a] = has[b]; has[b] = f;
    r = role[a]; role[a] = role[b]; role[b] = r;
    ss = snaps[a]; snaps[a] = snaps[b]; snaps[b] = ss;
    dropped = SwapInts(dropped, a, b); vfloor = SwapInts(vfloor, a, b);
    unclampedDrop = SwapBools(unclampedDrop, a, b); term = SwapInts(term, a, b);
    leads = SwapInts(leads, a, b); tried = SwapInts(tried, a, b);
    shows = SwapInts(shows, a, b); seen = SwapInts(seen, a, b);
    bound = SwapInts(bound, a, b); carries = SwapInts(carries, a, b);
    foreach (k in keys(named)) { named[k] = Other(named[k], a, b); }
    if (sizeof(hidden) > 0) { SwapHidden(a, b); }
    if (sizeof(doubted) > 0) { SwapDoubted(a, b); }
    kept = SwapKeys(kept, a, b);
    foreach (k in keys(copy)) { cs[Other(k, a, b)] = copy[k]; cs[Other(k, a, b)].from = Other(copy[k].from, a, b); }
    copy = cs;
    foreach (t in keys(pulls)) { ps[Of(Other(NodeOf(t), a, b), TermOf(t))] = pulls[t]; }
    pulls = ps;
    foreach (t in keys(slices)) { sl[Of(Other(NodeOf(t), a, b), TermOf(t))] = slices[t]; }
    slices = sl;
    foreach (p in keys(promises)) { pr[Of(Other(NodeOf(p), a, b), RankOf(p))] = true; }
    promises = pr;
    if (q.at != NoQuestion) {
      q.node = Other(q.node, a, b);
      if (q.at == AtLeader) { q.leader = Other(q.leader, a, b); }
      foreach (k in keys(q.confirmed)) { cf[Other(k, a, b)] = true; }
      q.confirmed = cf;
    }
    if (plan.at != NotSent) { plan.node = Other(plan.node, a, b); }
    if (plan.at == Hanging) { plan.by = Other(plan.by, a, b); }
    if (baseAt == Checked) { baseBy = Other(baseBy, a, b); }
    if (c.hands > 0) { SwapHandover(a, b); }
    if (c.repeats > 0) { SwapRepeated(a, b); }
  }

  fun SwapHidden(a: int, b: int) {
    var k: int; var hs: map[int, seq[int]];
    foreach (k in keys(hidden)) { hs[Other(k, a, b)] = hidden[k]; }
    hidden = hs;
  }

  fun SwapDoubted(a: int, b: int) {
    var k: int; var ds: map[int, bool];
    foreach (k in keys(doubted)) { ds[Other(k, a, b)] = true; }
    doubted = ds;
  }

  fun SwapHandover(a: int, b: int) {
    var k: int; var hs: map[int, int];
    foreach (k in keys(handing)) { hs[Other(k, a, b)] = Other(handing[k], a, b); }
    handing = hs;
    if (handedTerm > 0) { handedTo = Other(handedTo, a, b); }
  }

  fun SwapRepeated(a: int, b: int) {
    var k: int; var ps: map[int, tPull]; var sl: map[int, tSlice]; var cs: map[int, tCopy];
    foreach (k in keys(pullsAgain)) { ps[Of(Other(NodeOf(k), a, b), TermOf(k))] = pullsAgain[k]; }
    pullsAgain = ps;
    foreach (k in keys(slicesAgain)) { sl[Of(Other(NodeOf(k), a, b), TermOf(k))] = slicesAgain[k]; }
    slicesAgain = sl;
    foreach (k in keys(copiesAgain)) {
      cs[Of(Other(NodeOf(k), a, b), TermOf(k))] = copiesAgain[k];
      cs[Of(Other(NodeOf(k), a, b), TermOf(k))].from = Other(copiesAgain[k].from, a, b);
    }
    copiesAgain = cs;
  }
}

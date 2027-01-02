// SPDX-License-Identifier: MIT
// Automatic failover for bytecaskdb-cluster, as bytecaskdb-cluster/docs/
// cluster_design.md describes it: three nodes, the term record, and the external
// controller. The list of members changes in the rows of PTst/Members.p only.
//
// Read checks.txt first: it says what each check shows, what the properties A1 to
// D1 are, and what is not modelled. Then World.p, which has every step of the
// protocol, grouped by who takes it. Dirs.p has the directories of one node. A few rows
// have five nodes: PTst/FiveNodes.p.
// Sentences in quotes are from the document.

// ---------------------------------------------------------------------------
// The steps, by who takes them. A step is what is done, by which node, and an
// argument, mostly the other node or the term.
// ---------------------------------------------------------------------------

enum tDo {
  // > [cluster] "Even if two controllers overlap briefly, Node and TermStore CAS preserve 100% of safety"
  kRaise, kPromise, kName,
  // The leader.
  kPromote, kPromoteCrash, kPromoteCrashSent, kRegister, kWrite, kHearPull,
  // A follower.
  kAdopt, kPull, kPullOne, kIngest, kReport, kCopy, kCopyComplete, kSwap, kRewind, kConfirm,
  // ... whose ingest() throws: on what it pulls now, and on a slice that comes late.
  kPullThrows, kIngestThrows,
  // Any node.
  kVacuum,
  // A client: catch_up(), a plan that is refused, a plan whose reply is lost.
  kAsk, kAskByPlan, kQuestionArrives, kReturns, kSendPlan, kPlanArrives, kPlanLands,
  // An application: a snapshot from db(), wait() for its position, and a plan on it.
  kTake, kWait, kCheckBase, kCommitBase,
  // ... and commit() with Ack::Caller returns Committed.
  kCallerReturns,
  // A plan hangs on a node that has stepped down, and ends there. 1: the one on the snapshot.
  kPlanEnds,
  // Crashes and failures.
  kRestart, kPowerCut, kLoseDisk, kWriteThrows, kPlanThrows, kResume, kRegistrationLands,
  // Changing the members: the leader, and the store when an answer is late or lost.
  kAdd, kAddRunning, kChange, kChangeSent, kChangeLands, kReadList, kForget,
  // The same where the record answers late: a read is asked for, and its answer is used.
  kAskList, kUseList,
  // Handing over: the leader. The last one answers NotLeading.
  kHandBegin, kHandNotYet, kHandRaise, kHandAnswer,
  // A message is delivered a second time: which one, and when.
  kKeepPull, kKeepSlice, kKeepCopy, kPullAgain, kSliceAgain, kCopyAgain,
  // The operator.
  kRecordLost, kStartAgain, kDisksLost, kRankRest, kStartControllers,
  // Assert a follower shows a committed position it already holds (5-node snapshot gap check).
  kCheckShows,
  // ... who changes the members and goes by what his calls answer.
  kCall, kUndo, kDone,
  // The failures end. Do commits go on, also when the leader is not heard for a time, does
  // catch_up() return, and can a leader hand over?
  kGoOn, kGoOnUnheard, kGoIdle, kGoAlone, kGoHandOver,
  // What the text forbids. Variants only.
  kReadPosition, kForkedLearns, kResumeAndLead, kOldCopied, kOldMachine, kRestoreRecord, kReadLogs, kOldChooser, kChangeTwo, kCopyAnswered
}

type tStep = (what: tDo, node: int, arg: int);

fun Step(what: tDo, node: int, arg: int): tStep { return (what = what, node = node, arg = arg); }

// ---------------------------------------------------------------------------
// One rule of the document removed or changed per variant. checks.txt says which
// of them must fail and with what. Reference is the text as it stands.
// ---------------------------------------------------------------------------

enum tVariant {
  Reference,

  // The term record.
  RegisterUnfenced,       // a marker is registered whatever the term is by now
  RegisterTwice,          // two leaders register in one term
  RecogniseAny,           // a leader takes any marker registered for its term for its own
  RegisterAfterAck,       // the leader registers its marker after it acknowledges
  MarkersPruned,          // the record keeps the last marker only
  PruneAllOlder,          // pruning leaves no marker of an earlier term
  RecordRestored,         // the record of term 1 comes back from a backup
  OldAnswerUsed,          // a leader has two calls to the record at a time, and uses an old answer late

  // Terms, promises, and naming a leader.
  ReportWithoutPromise,   // a node reports its position and stays in the old term
  LeaderKeepsLeading,     // a leader promises and goes on leading the old term
  ReportOldTerm,          // a position reached after the promise goes to the old leader
  OldReports,             // reports for a lower term are used for a higher one
  OnePromise,             // one promise is enough
  ReportShown,            // a promise reports what the node shows, not what it holds
  LongestLogWins,         // the best log is the highest sequence
  RankTermOnly,           // the best log is the highest term, whatever its sequence
  MarkersOrderLeaders,    // the best log is decided by a random marker id
  UnknownMarkerLowest,    // a last marker nobody registered ranks below all
  UnknownMarkerHighest,   // ... or above all
  UnknownMarkerExtends,   // ... or its entries count for the marker below it
  AnyUnknownCuts,         // a marker nobody registered cuts the log also below a registered one
  BlindAndExtends,        // both: its entries count, and the leader is named blindly
  AnyPromised,            // any node that promised may be named, once a majority has
  SickLeftOut,            // what a node that cannot lead holds is not compared
  NameSick,               // the best log is named, also if its node says that it cannot lead
  NeverNamesThem,         // a node that says so is never named
  NameAnyEligible,        // any node that may be named is, though another that promised ranks higher
  CallerAnyTerm,          // commit() returns with here = true on a node that has adopted a higher term
  NameAtMajority,         // the chooser does not wait for the others once a majority has promised
  NoUnitBoundarySnapshots,// ingest() takes only one snapshot at slice end, not per commit unit above committed
  RewindUnregistered,     // a forked follower rewinds against a stale leader of another term
  RewindPastVacuum,       // vacuum drops values superseded by uncommitted writes and rewind skips the floor check
  VacuumUnclamped,        // vacuum fails to clamp retain_after <= committed_snap, losing entries in (committed_snap, retain_after] on rewind

  // Handing over.
  HandoverEarly,          // the leader does not wait for the node it hands over to
  HandoverUncommitted,    // it waits for that node only, not until its whole log is committed
  HandoverTakesPlans,     // it goes on taking plans
  HandoverTakenLate,      // it does not wait for a plan that it has taken and not applied yet
  HandoverToRemoved,      // it raises the term though the chosen node is not a member any more
  HandoverLeadsAgain,     // it answers NotLeading, is named all the same, and leads

  // Leading and committing.
  EmptyNodeLeads,         // a named node leads though its data is gone
  ResumeAndLead,          // a leader that needed resume() goes on in its term
  FailedLeaderAnswers,    // a leader whose engine failed goes on answering
  ResumeByHand,           // a node whose engine failed waits for the application to call resume()
  PlanOutlivesTerm,       // a node is promoted while a plan that it took in an earlier term hangs
  AckAlone,               // a commit on the leader is acknowledged at once
  AckBeforeOwnMarker,     // a majority counts below the leader's own marker
  CountRefused,           // the position of a pull the leader refused is counted

  // What a read shows, and what a pull carries.
  ReadLiveState,          // snapshot() returns the engine's live state, as db() does
  ForkedLearns,           // a node told that it has forked uses the committed position
  LearnWithoutIngest,     // it is used though ingest() refused the slice it came with
  KeepUnshown,            // snapshots not shown yet outlive the swap of a directory
  ShownAtOnce,            // a copy is shown as soon as it is swapped in
  ReadAllAfterRestart,    // a restarted node shows all it recovered
  ShowBelowRecovered,     // ... or a position below that
  NoMarkerSnapshot,       // a leader takes no snapshot after its marker
  NoResumeSnapshot,       // a node takes none after resume()
  PullWaitsForEntries,    // a waiting pull is answered only when there are entries
  ToldOnce,               // ... when the committed position is above what the leader sent that node last
  MovedWhileWaiting,      // ... when it has moved since the pull arrived
  BoundUntold,            // a higher bound for vacuum answers no pull
  CarriesRefused,         // a pull carries what came with a refusal
  CarriesNotIngested,     // ... or with a slice that ingest() refused
  CarriesOverSwap,        // ... or what the node used before its directory was swapped
  CarriesAll,             // ... all three

  // Refusals, and plans that wrote nothing.
  RefusalUnconfirmed,     // answered without asking the members
  RefusalUncommitted,     // answered without waiting for the commit
  RefusalKnownCommit,     // it waits for the committed position, not the end of the log
  RefusalCheckedLast,     // the position is taken before the check

  // catch_up(), and a lost reply.
  AnswerUnconfirmed,      // it is answered without asking a majority
  ConfirmAnyTerm,         // a node in a later term confirms too
  ConfirmedEarlier,       // confirmations from before the question are used
  AnswerKnownCommit,      // a new leader answers with the commits it knows of
  AnswerCommitted,        // the answer is the committed position, not the end
  AnswerPositionLast,     // the position is taken after the confirmations
  ReturnsEarly,           // it returns before the node shows the position
  PlanWithoutTerm,        // a leader takes a plan sent to another term
  NoSettle,               // catch_up() leaves the lost request alone

  // A snapshot from db(), and a plan on it.
  BaseBySequence,         // commit() compares the base's sequence with the leader's log, not its marker
  WaitOnHeld,             // wait() goes by what the node holds, not by what it shows
  WaitBySequence,         // wait() compares sequences only
  WaitBelow,              // it compares markers before the node has come to the position

  WaitOtherOnHeld,        // it compares markers with what the node holds, not with what it shows
  WaitOnlyAtEnd,          // it compares markers only once the node shows as much as the position has
  WaitNeverAsks,          // it does not ask the leader about a position above what the node shows
  WaitOnRunningAsk,       // ... or takes the answer of a catch_up() that was running before

  // Messages delivered twice.
  CopyAnswered,           // the answer to an earlier request for a copy is taken for the answer to this one
  LowerPullCounts,        // a pull below the same member's earlier report is one too

  // A position, and the marker there.
  PullAcrossSwap,         // a pull has the position of the directory before a swap, and the marker of the one after
  PromiseAcrossSwap,      // ... a promise has, or the same across a rewind

  // Copies, lost disks, restarts.
  EmptyNodeCounts,        // a node that lost its data promises and is counted
  PartialCopyCounts,      // a node being copied counts from its first slice
  CopyKeptOnLead,         // a node leads and keeps its copy, which replaces the directory later
  CopyKeptOnIngest,       // ... a node ingests an entry and keeps it
  CopyKeptOnThrow,        // ... or gives it up only when ingest() has returned, and it throws
  CopyKeptForAnother,     // ... a node learns of another leader and keeps it
  CopyWaitsForEver,       // ... and waits for the rest of it, which the old leader does not send
  CopyOfTwoDirectories,   // a copy goes on though its leader has replaced its own directory since it began
  RenamesUnsynced,        // renames are synced only before something is removed
  GivenUpUnsynced,        // ... the rename of a copy that is given up
  RemoveForked,           // a forked directory is removed before the copy
  RemoveForkedCounts,     // ... and the empty node still counts
  StopForked,             // a forked node stops instead of copying automatically
  OldMachineReturns,      // the machine that was replaced comes back under the same id
  OldMachineEmptied,      // ... with its directory removed, so that it is copied like any other
  BackupUsed,             // a node starts from an older directory of its own
  StartWithoutAsking,     // a restarted node goes back to the leader it started with
  OpenAsLeader,           // a restarted leader leads again in its term

  // Vacuum.
  RetainMajority,         // retain_after follows the majority
  RetainHeard,            // a member that has not reported is ignored
  RetainUnbounded,        // a node no leader has sent a bound uses its own position
  BoundKept,              // a node keeps the bound that was sent for the directory before
  ReportsKept,            // a leader that leads again uses the reports of its earlier term

  // Starting a cluster.
  StartBehind,            // a member that has not reached the leader's position stays
  StartAlone,             // only the leader has data
  StartRunning,           // the old leader is not stopped before the record is used

  // A majority of the disks is lost.
  DisksLostRunning,       // the nodes go on after the operator has read the logs
  DisksLostCopyMissed,    // a node with a lost disk is not opened, so its complete copy does not count

  // The record is lost.
  LostLongest,            // the longest log of all is taken
  LostAnyMajority,        // any majority is taken, not the one that agrees the furthest
  LostPastMarker,         // two logs count as the same past a marker that one of them lacks
  LostWithoutOne,         // the rule is used though one node has no data and the others differ
  LostShorter,            // with one node's data gone, the shorter of the other two logs is taken
  LostRunning,            // the nodes go on after the operator has read the logs
  LostNextHighest,        // the chosen node cannot be promoted: the highest position among all others is taken
  LostByList,             // it is promoted and cannot be started: the best by the list that its promotion returned
  LostChooserRuns,        // a chooser that read the old record is not stopped
  LostCopyLeft,           // a node opened without the store leaves its copy where it is
  LostEmptiedAtOnce,      // all nodes that have forked from the chosen one are emptied at once
  LostBehind,             // a node that has not reached the chosen one starts with its own log
  LostControllerAtOnce,   // the controllers start before the chosen leader's marker is committed
  LostFirstTermOne,       // the new record begins at term 1 again
  LostRedoAsGone,         // the operator begins again as if the record that he made were gone, and takes the longest log
  LostOneListStarts,      // a node that was just removed is in the new list, and starts with its directory
  LostOneListEmptied,     // such a node is emptied before the chosen leader's marker is committed
  LostNextByRank,         // the chosen leader cannot lead, no other log has a marker that the record holds, and any is taken
  LostMarkersDropped,     // he makes a new record where there is one, without its markers

  // Adding and removing members.
  ChangeBeforeMarker,     // the leader changes the list before its own marker is on a majority
  ChangeBeforeAcked,      // ... before all that it has acknowledged is on a majority of the present one
  ChangeUnfenced,         // a change is made whatever the record is by now
  TwoAtOnce,              // one change removes a node and adds another
  LeaderRemovesItself,    // the leader takes itself out, and goes on
  OldListForEver,         // a leader goes on with the list that it began with
  ReadsOnce,              // a leader does not read the record again after a lost answer
  ElectOnFirstList,       // a chooser goes by the first list
  OutsidersPromise,       // a node outside the list, or one that is being added, promises and is counted
  OutsidersConfirm,       // ... confirms the term and is counted
  JoinerCounted,          // a node that is being added is counted for commits
  RemovedCounted,         // a node that was removed is
  RemovedServed,          // a node that was removed is not refused
  JoinerKeepsDirectory,   // a node that is being added is not copied if its directory is on the history
  JoinerBelowCopy,        // its pulls are accepted below the end of the copy it was given
  JoinerUnbounded,        // vacuum does not count it
  JoinerRaised,           // a further copy raises the position that vacuum counts it at
  EarlierCopyCounts,      // a copy begun before the call and finished after it is the one it is given
  ForgetsAtOnce,          // an addition is ended while its swap is open
  WithoutNext,            // a change is made though no majority of the next list holds what is committed
  NextAtCall,             // ... though it holds only what was committed when the call was made
  ChangeByNextList,       // the leader changes the list when the next one has no majority without what it asks for
  AddedWithoutData,       // it is made a member at once, and copied after that
  CommittedGoesBack,      // the committed position falls when a new list has reached less
  LostListBefore,         // the record is lost: the list before the last change is used, odd or even
  LostLastList,           // ... the last one, odd or even
  LostOlderList,          // ... the first one, two changes ago
  LostSettledList,        // ... the last one, if its leader had all it acknowledged on a majority of it
  DoneAtOnce,             // a call answers Done as soon as the leader has read the new list
  LostRemovedIgnored,     // the operator looks for the longest log among the nodes of the last list only
  LostChosenLeftOut,      // the new record does not have the chosen node among the members

  // Second line of defence: what is removed here breaks nothing by itself.
  SendBeforeRegister,     // slices leave before the marker is registered
  RankFromMarker,         // an unregistered marker's own sequence is the position, which overstates it
  NameBlindly,            // the leader is named without compare-and-swap
  EmptyConfirms,          // a node without data confirms the term
  LearnOldTerm            // the committed position in a reply of an older term is used
}

// Situations a reference run must be able to reach. `deny` makes the model
// assert that the chosen one cannot happen.
enum tReach {
  Nothing,
  RcUnregisteredSpread,// a marker its term never registered, received from a later leader
  RcUnknownBelow,      // a leader acknowledges, with such a marker below its own
  RcNamedBelow,        // a node is named though one that promised ranks higher
  RcNamedInTurn,       // a node that said that it cannot lead is named, since no other can
  RcCannotTell,        // a node without data says that it cannot tell whether the leader is there
  RcSwappedAtOpen,     // a complete copy is swapped in when the node opens
  RcGivenUp,           // a complete copy is given up
  RcRewound,           // a forked follower rewinds its tail via DB::truncate_after instead of copying
  RcLateAck,           // an old leader acknowledges after the next one is named
  RcLateSlice,         // a slice from an older term arrives after the promise
  RcOldEntryAcked,     // an entry of an older term becomes committed
  RcThirdTerm,         // a third leader acknowledges a commit
  RcCopiedVotes,       // a node that lost its data is counted again and elects
  RcAnsweredLater,     // catch_up() ends in a later term than the plan was sent in
  RcAppliedUnknown,    // the lost request was applied and is read back
  RcRefusedUnknown,    // the lost request was refused by SETTLE
  RcAbandonedUnknown,  // the lost request is in a log that lost
  RcOtherHistory,      // the lost request's position belongs to another history
  RcRefused,           // a refusal is answered, in a term after the first
  RcRefusedStale,      // a replaced leader cannot answer one: NotApplied
  RcHung,              // catch_up() returns, the lost request is absent, and it still hangs on an earlier leader
  RcHungLeadsAgain,    // ... and that node leads again after it has ended
  RcCameBack,          // a write whose apply_batch threw is there after resume()
  RcPartCameBack,      // a part of a slice whose ingest() threw is
  RcLanded,            // a marker is registered after its node crashed
  RcLostForked,        // the record is lost after a commit, with an unregistered marker and three histories
  RcLostOneGone,       // ... with one node's data, and the others on one history
  RcAgainLed,          // failover is started again, and a second leader of the new record acknowledges
  RcCopyCounted,       // two disks are lost, a complete copy is found, and a leader of the same record acknowledges
  RcBehindAck,         // a leader acknowledges on a list that is not the record's any more
  RcBehindReplaced,    // ... and one that was elected on the new list acknowledges after it
  RcJoinerNeeded,      // a commit needs the node that was added
  RcAddedAgain,        // ... and this node was removed before, with its directory
  RcBelowCopy,         // a pull of the old directory arrives after the copy was given, and is refused
  RcCommittedWaits,    // a new list has reached less than what was committed
  RcAlone,             // a leader is the only member left, and acknowledges
  RcRestartedJoining,  // a node restarts while it is being added, and its copy is given up
  RcOverlappingLists,  // two leaders count on lists that are not the same
  RcOldAnswer,         // an answer of the record is used, and the list has changed since
  RcEarlierCopy,       // a node that is being added swaps in a copy that was begun before that
  RcUndone,            // an addition that was never Done is removed, and that is Done
  RcUndoneRemoval,     // a removal that was made and never Done is undone, and that is Done
  RcAddedRunning,      // a node that was removed is a member again, and never stopped
  RcRemovedChosen,     // the only node with a commit is one that is not in the last list
  RcCopyGoesOn,        // a copy that was begun in an earlier term, from the same leader, is swapped in
  RcCopyOfAnother,     // a copy is given up because the node learns of another leader
  RcBaseRefused,       // a plan is refused for the marker of its base alone
  RcBaseLater,         // a plan is Committed, and nothing of the last writes in its base was when it was taken
  RcBaseReached,       // wait() returns Reached for such a snapshot
  RcBaseOther,         // ... or OtherHistory
  RcWaitBelow,         // ... or OtherHistory, before the node shows as much as the snapshot had
  RcWaitAsked,         // ... or OtherHistory, which only the leader's answer could tell
  RcHandedOver,        // a leader hands over, and the chosen node leads next
  RcHandedToAnother,   // ... another node does
  RcHandedLater,       // ... it had given up before, and taken a plan since
  RcTakenBefore,       // ... a plan that it had taken before is written while it waits
  RcTakenAfter,        // ... it takes a plan again after it tried to raise the term
  RcHandedAway,        // a leader would raise the term for a node that is not a member any more
  RcCallerLost,        // a write that commit() acknowledged with Ack::Caller is not in the next leader's log
  RcCallerKept,        // ... it is, and only the caller had it of those that promised
  RcCallerLate,        // ... because that leader had been named before commit() returned
  RcPullAgain,         // a pull that is delivered again raises a report
  RcSliceAgain,        // a slice that is delivered again brings entries
  RcRecoverLed,        // failover is started again, and a leader that the controllers chose acknowledges
  RcRedone,            // the operator begins again, since he does not know that the chosen leader's marker is committed
  RcHeldBack,          // the operator does not start a node that is on one of the two lists only
  RcRankedRest,        // a majority of five disks is lost, and the logs that are left are ranked
  RcCopyAgain          // a request for a copy that is delivered again makes the leader forget a report
}

// One instance: how much may happen in it. PTst/Tests.p has one per test.
type tCfg = (
  variant: tVariant,
  deny: tReach,

  nodes: int,      // 3, 4 or 5 with changes, or 5 for what three do not show
  members: int,    // with changes: the first so many are in the list at the start

  // How often.
  terms: int,      // the highest term the choosers raise to
  writes: int,
  restarts: int,
  losses: int,     // disks lost
  fails: int,      // apply_batch calls that throw on a leader
  throws: int,     // ingest() calls that throw on a follower
  asks: int,       // questions: catch_up() calls, or plans that are refused
  vacuums: int,
  changes: int,    // of the list of members
  hands: int,      // handovers begun
  repeats: int,    // messages that are delivered a second time
  forgets: int,    // additions that remove_member ends
  slow: int,       // reads of the record whose answer comes at any later moment

  // What.
  cuts: bool,      // a slice may end after one entry
  late: bool,      // a slice being applied when the node promises still lands
  reads: bool,     // track what each node shows
  request: bool,   // one plan whose reply is lost
  base: bool,      // one snapshot from db() that an application keeps, and a plan on it
  waits: bool,     // ... no plan on it, but wait() as the text has it, which may ask the leader
  caller: bool,    // one write acknowledged with Ack::Caller, and the chooser names the best log
  here: bool,      // ... on a follower, and nothing excuses its loss
  heard: bool,     // ... and every node but the last leader answers the chooser, which waits for them
  refusals: bool,  // a question may also be a plan that is refused or writes nothing
  full: bool,      // they throw because the disk is full, for good: resume() never works
  names: bool,     // a copy is fetched under one name and complete under another
  rewind: bool,    // a forked follower may rewind its tail via DB::truncate_after instead of copying
  lands: bool,     // a leader may crash with its registration still on its way
  unsure: bool,    // the answer to a change of the list may be lost, and the change lands later or never
  was: bool,       // a node outside the list was a member: it has its directory, and a pull on its way
  running: bool,   // a node that was removed may be added again without a restart
  told: bool,      // the operator knows of the lists what his calls answered, and nothing else
  quits: bool,     // a leader that hands over may answer NotLeading before a node is named

  // From where, and to what end.
  // > [cluster] *Starting a cluster*
  fresh: int,      // 1 all equal, 2 node 2 empty
  script: seq[tStep], // steps to take first
  goesOn: bool,    // from any state: do failures ending lead to a commit?
  idle: bool,      // ... and to a catch_up() that returns, without another write? Pulls wait as the text says
  gone: bool,      // ... and can the leader remove all others, if they are gone for good, and commit?
  hand: bool,      // ... and can the leader hand over to a chosen node?
  lost: bool,      // from any state the record may be lost, and the operator chooses. The run ends there
  again: bool,     // the same once, and he goes on to start failover again with a new record
  unfit: bool,     // ... and the node he chose may not be fit to be promoted, or to be started as leader
  other: bool,     // ... and he may want any other list from then on
  olds: bool,      // ... and the other nodes start with the directories they have, as the text says
  missed: bool,    // ... and he may have missed one that still runs
  recent: int,     // markers of earlier terms that a leader leaves in the record
  rest: bool,      // when a majority of the disks is lost, the logs that are left are ranked
  disks: bool,     // when fewer than two nodes have data, the operator goes on. The record is there

  fold: bool       // merge states that differ only in the nodes' names; no trace
);

// ---------------------------------------------------------------------------
// What a node, a message and a client hold.
// ---------------------------------------------------------------------------

// > [cluster] "Its role: following, promoting, or leading."
enum tRole { Following, Promoting, Leading }

// A pull is named by its term and the node that sends it, a promise by its rank and
// its node. Both are one number: the checker sees two maps as equal only if their
// keys are numbers.
fun Of(node: int, x: int): int { return x * 10 + node; }
fun NodeOf(k: int): int { return k - k / 10 * 10; }
fun TermOf(k: int): int { return k / 10; }
fun RankOf(k: int): int { return k / 10; }

type tPull = (pos: int, marker: int);
type tSlice = (entries: seq[int], committed: int, bound: int, markerPos: int);

// A directory beside the node's own. complete: it has the second name. undone: a
// rename that is not on the disk yet has put it out of use, and a power cut brings
// it back; never so by the text, which syncs every rename at once. from: the leader it is
// a copy of.
type tCopy = (entries: seq[int], dropped: int, vfloor: int, complete: bool, undone: bool, from: int);

// The question in progress: catch_up(), or a plan that is refused or wrote
// nothing, which is answered in the same way.
enum tAsked { NoQuestion, OnItsWay, AtLeader, Answered }
type tQuestion = (
  at: tAsked,
  byPlan: bool,
  node: int, leader: int,
  position: int, marker: int,     // what the leader answers with
  checked: int,                   // the end of the log the plan was checked against
  confirmed: map[int, bool],
  settles: bool,                  // it settles the lost plan of this node
  before: int                     // for the properties: what was acknowledged when it began
);

// No question. Written out: default() gives an enum in a tuple a value that the
// checker prints, and counts, as another state.
fun NobodyAsks(): tQuestion { var q: tQuestion; q.at = NoQuestion; return q; }

// The one plan whose reply is lost, and where a leader applied it. Hanging: the leader `by` has
// taken it, and its engine has not admitted it yet.
enum tSent { NotSent, Sent, Hanging, Applied, Settled }
type tPlan = (at: tSent, term: int, node: int, by: int, position: int, marker: int);

// The one snapshot that an application keeps, and the plan it built on that.
enum tKept { NotTaken, Taken, Checked, Placed }
enum tWaited { NoAnswer, ReachedIt, IsOther }

// ---------------------------------------------------------------------------
// Logs. A write is a positive number, a change marker a negative one: its id.
// Position p holds entry p - 1; position 0 is before the first entry.
// ---------------------------------------------------------------------------

// The marker in force at position p, 0 for the origin.
fun MarkerAt(l: seq[int], p: int): int {
  p = p - 1;
  while (p >= 0) {
    if (l[p] < 0) { return l[p]; }
    p = p - 1;
  }
  return 0;
}

// Where the last marker is, as a position.
fun LastMarkerPosition(l: seq[int]): int {
  var p: int;
  p = sizeof(l);
  while (p > 0) {
    if (l[p - 1] < 0) { return p; }
    p = p - 1;
  }
  return 0;
}

// The leader's check on a position: a node ahead of it, or with another marker
// at that sequence, has forked.
fun OnHistory(l: seq[int], leader: seq[int]): bool {
  return sizeof(l) <= sizeof(leader)
      && MarkerAt(l, sizeof(l)) == MarkerAt(leader, sizeof(l));
}

// > [cluster] "Two logs agree up to the end of the shorter one, or up to the first marker
// > that only one of them has, without it."
// Lengths and markers only.
// `past` is 0; 1 counts that marker too.
fun Agree(a: seq[int], b: seq[int], past: int): int {
  var i: int; var end: int;
  end = Min(sizeof(a), sizeof(b));
  while (i < end) {
    if (a[i] != b[i] && (a[i] < 0 || b[i] < 0)) { return Min(end, i + past); }
    i = i + 1;
  }
  return end;
}

fun First(l: seq[int], n: int): seq[int] {
  var r: seq[int];
  var i: int;
  while (i < n) { r += (i, l[i]); i = i + 1; }
  return r;
}

// The commits up to position p, with the markers between them: a marker that
// nothing follows is nobody's commit.
fun Commits(l: seq[int], p: int): seq[int] {
  while (p > 0 && l[p - 1] < 0) { p = p - 1; }
  return First(l, p);
}

// Entry by entry, for the properties only. No node can do this.
fun IsPrefix(a: seq[int], b: seq[int]): bool {
  var i: int;
  if (sizeof(a) > sizeof(b)) { return false; }
  while (i < sizeof(a)) {
    if (a[i] != b[i]) { return false; }
    i = i + 1;
  }
  return true;
}

fun OneLine(a: seq[int], b: seq[int]): bool {
  return IsPrefix(a, b) || IsPrefix(b, a);
}

fun Min(a: int, b: int): int { if (a < b) { return a; } return b; }
fun Max(a: int, b: int): int { if (a > b) { return a; } return b; }

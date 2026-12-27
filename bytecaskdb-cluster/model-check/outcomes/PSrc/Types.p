// SPDX-License-Identifier: MIT
// The words of the cluster design's "Commit outcomes and lost replies".

enum tOutcome { NoOutcome, Committed, Conflict, NotApplied, Unknown }

// One call over the Transport, as its caller sees it. Dead: it reached a
// leader that has died since, so no answer can come.
enum tCall { NoCall, Flying, AtLeader, Answered, Dead }

// A thread in commit(). Sent and Settling have a call out; Reaching has its
// outcome and waits until the node holds the write.
enum tThread { Idle, Sent, Settling, Reaching, Returned }

// What the leader remembers of a request. Refused: settled before it arrived.
// Throwing: apply_batch failed under it. Checked: only in the mutant
// AcceptInTwoSteps.
enum tRequest { Unseen, Refused, Checked, Running, Appended, Throwing, Ended }

enum tMemory { NotKnown, Open, Closed }

// A thread in catch_up().
enum tCatchUpStep { NotStarted, Working, SettlingOne, Asking, Waiting, Succeeded, Failed }

enum tVerdict { NoVerdict, SeenPresent, SeenAbsent }

// One rule of the design taken away or bent.
enum tMutant {
  LostIsConflict, PlanSentAgain, ThrowIsNotApplied, HereWithoutWait, HereFalseIsNotApplied,
  DegradedTakesPlan, AnswerBeforeSync,
  ConflictWithoutWait, ConflictPositionFirst, ConflictWithUnpublished,
  SettleForgets, NumberAboveLowestForgotten, AnsweredNumberReleased, RunningNumberTaken,
  LowerNumberTaken, OlderNumberLowers, OtherSessionsNumber, LowestBeforeRunning,
  UnknownHoldsLowest, PassedWhileRunningIsKept, InFlightIsDone, UnsentLeftOut,
  OutcomeDroppedWhenAnswered, LetGoSaysNotApplied,
  SettleIgnoresRunning, AcceptInTwoSteps, WaitersForgotten,
  OpenEndsNothing, OpenAnswersAtOnce, OpenEndsWhenAnswered, OpenWaitsForLastOnly,
  OpenIgnoresThrowing,
  OpenNamesNothing, RefusalHidesId, TwoOpensAtOnce, OpenSentAgain, PlanBeforeOpenAnswered,
  UnknownSessionTakesPlan, UnknownSessionSaysNotApplied, EndedSessionSaysNotApplied,
  NotLeaderSaysNotApplied,
  AnyRefusalReplaces, AnyUnknownReplaces,
  CatchUpWithoutSession, CatchUpWithoutSettle, CatchUpSettlesAll, AskBeforeSettle,
  AskInAnySession, AskAnyLeader, PositionFirst, CatchUpWithoutWait, RunningCatchUpCounts,
  // Not rules of the package: the transport's promise, "at most once", and the
  // operator's, "an id belongs to one running process". Nodes 1 and 2 are then
  // two processes under one id.
  TransportDeliversTwice, TwoProcessesOneId,
  // Not a mutant: another reading. Unknown to a SETTLE in a session that is not
  // open makes the node replace it, not only the refusal of a plan or question.
  SettleRefuses
}

type tConfig = (
  plans: seq[int],      // the node each plan is committed on; 0 is the leader
  catchUps: seq[int],   // the node each catch_up() runs on
  conflicts: bool,      // the leader may refuse a plan for the last published write
  // Faults the environment may still inject.
  losses: int,          // calls that end without their answer
  nodeCrashes: int,
  leaderCrashes: int,
  failures: int,        // apply_batch failures, each degrading the leader
  replacements: int,    // the leader comes back as a follower, and nodes still ask it
  maxOpens: int,        // 0: no limit. After that many OPENs the calls that wait for one time out
  promises: set[string],  // the ones that are checked: O1 to O9, but where a row says so
  mayKeep: int,         // O10: requests the leader may remember and should have forgotten. 0 is the design
  broken: set[tMutant],
  deny: string          // a situation claimed never to happen
);

type tAnswer = (outcome: tOutcome, at: int, refused: bool);

// One step: what happens, and to which plan, session, node or catch_up().
type tAct = (string, int);

event eStep;

// SPDX-License-Identifier: MIT
// The design on one node with one commit and one catch_up().
fun AsDesigned(): tConfig {
  var c: tConfig;
  c.plans += (0, 1);
  c.catchUps += (0, 1);
  c.promises += ("O1");
  c.promises += ("O2");
  c.promises += ("O3");
  c.promises += ("O4");
  c.promises += ("O5");
  c.promises += ("O7");
  c.promises += ("O8");
  c.promises += ("O9");
  return c;
}

fun Faults(c: tConfig, losses: int, nodeRestarts: int, leaderRestarts: int, failures: int): tConfig {
  c.losses = losses;
  c.nodeCrashes = nodeRestarts;
  c.leaderCrashes = leaderRestarts;
  c.failures = failures;
  return c;
}

// The leader comes back as a follower of a new one, which holds all that it had.
fun Replaced(c: tConfig): tConfig { c.replacements = 1; return c; }

// Where the commit and the catch_up() run. 0 is the leader.
fun Commit(c: tConfig, n: int): tConfig { c.plans[0] = n; return c; }
fun CatchUp(c: tConfig, n: int): tConfig { c.catchUps[0] = n; return c; }
fun AlsoCommit(c: tConfig, n: int): tConfig { c.plans += (sizeof(c.plans), n); return c; }
fun AlsoCatchUp(c: tConfig, n: int): tConfig { c.catchUps += (sizeof(c.catchUps), n); return c; }
fun CatchUpNowhere(c: tConfig): tConfig { c.catchUps = default(seq[int]); return c; }
fun Conflicts(c: tConfig): tConfig { c.conflicts = true; return c; }

// Nodes 1 and 2 are two processes under one id. They end each other's sessions
// without end, so all their calls time out after `opens` OPENs.
fun OneId(c: tConfig, opens: int): tConfig {
  c.broken += (TwoProcessesOneId);
  c.maxOpens = opens;
  return c;
}

// Four commits and three catch_up() on the leader and two other nodes.
fun Larger(c: tConfig): tConfig {
  return Conflicts(AlsoCatchUp(AlsoCatchUp(AlsoCommit(AlsoCommit(AlsoCommit(c, 1), 2), 0), 1), 0));
}

// O10 too: the leader forgets what it has no use for. It may keep `requests`,
// so that a mutant has to pass more than that.
fun Forgets(c: tConfig, requests: int): tConfig {
  c.promises += ("O10");
  c.mayKeep = requests;
  return c;
}

// The one promise a mutant is shown to break, since some break several.
fun Only(c: tConfig, promise: string): tConfig {
  c.promises = default(set[string]);
  c.promises += (promise);
  return c;
}
fun Without(c: tConfig, promise: string): tConfig { c.promises -= (promise); return c; }
fun Break(c: tConfig, m: tMutant): tConfig { c.broken += (m); return c; }
fun Deny(c: tConfig, s: string): tConfig { c.deny = s; return c; }

// The design. An OPEN, a plan or a SETTLE that its caller gave up on may arrive at any later time
machine TLostReplies {
  start state S { entry { new Cluster(Faults(AsDesigned(), 4, 0, 0, 0)); } }
}
test tcLostReplies [main=TLostReplies]: { TLostReplies, Cluster };
machine TNodeRestart {
  start state S { entry { new Cluster(Faults(AsDesigned(), 2, 1, 0, 0)); } }
}
test tcNodeRestart [main=TNodeRestart]: { TNodeRestart, Cluster };
machine TLeaderRestart {
  start state S { entry { new Cluster(Faults(AsDesigned(), 2, 0, 1, 0)); } }
}
test tcLeaderRestart [main=TLeaderRestart]: { TLeaderRestart, Cluster };
machine TFailedSync {
  start state S { entry { new Cluster(Faults(AsDesigned(), 1, 0, 1, 1)); } }
}
test tcFailedSync [main=TFailedSync]: { TFailedSync, Cluster };
machine TThreeRestarts {
  start state S { entry { new Cluster(Faults(AsDesigned(), 0, 1, 2, 1)); } }
}
test tcThreeRestarts [main=TThreeRestarts]: { TThreeRestarts, Cluster };
machine TEveryFault {
  start state S { entry { new Cluster(Faults(AsDesigned(), 1, 1, 1, 1)); } }
}
test tcEveryFault [main=TEveryFault]: { TEveryFault, Cluster };
machine TConflictReply {
  start state S { entry { new Cluster(Conflicts(Faults(AlsoCommit(AsDesigned(), 0), 2, 0, 0, 0))); } }
}
test tcConflictReply [main=TConflictReply]: { TConflictReply, Cluster };
machine TOtherNode {
  start state S { entry { new Cluster(Commit(Faults(AsDesigned(), 1, 0, 1, 0), 2)); } }
}
test tcOtherNode [main=TOtherNode]: { TOtherNode, Cluster };
machine TLeadersCommit {
  start state S { entry { new Cluster(Commit(Faults(AsDesigned(), 1, 0, 1, 1), 0)); } }
}
test tcLeadersCommit [main=TLeadersCommit]: { TLeadersCommit, Cluster };
machine TLeadersCatchUp {
  start state S { entry { new Cluster(CatchUp(Commit(Faults(AsDesigned(), 0, 0, 1, 1), 0), 0)); } }
}
test tcLeadersCatchUp [main=TLeadersCatchUp]: { TLeadersCatchUp, Cluster };
machine TTwoCommits {
  start state S { entry { new Cluster(Faults(AlsoCommit(AsDesigned(), 1), 2, 0, 0, 0)); } }
}
test tcTwoCommits [main=TTwoCommits]: { TTwoCommits, Cluster };
machine TTwoCommitsNodeRestart {
  start state S { entry { new Cluster(Faults(AlsoCommit(AsDesigned(), 1), 1, 1, 0, 0)); } }
}
test tcTwoCommitsNodeRestart [main=TTwoCommitsNodeRestart]: { TTwoCommitsNodeRestart, Cluster };
machine TTwoCommitsRestarts {
  start state S { entry { new Cluster(Faults(AlsoCommit(AsDesigned(), 1), 0, 1, 1, 0)); } }
}
test tcTwoCommitsRestarts [main=TTwoCommitsRestarts]: { TTwoCommitsRestarts, Cluster };
machine TTwoCommitsLeaderRestart {
  start state S { entry { new Cluster(Faults(AlsoCommit(AsDesigned(), 1), 1, 0, 1, 0)); } }
}
test tcTwoCommitsLeaderRestart [main=TTwoCommitsLeaderRestart]: { TTwoCommitsLeaderRestart, Cluster };
machine TTwoCommitsFailedSync {
  start state S { entry { new Cluster(Faults(AlsoCommit(AsDesigned(), 1), 0, 0, 1, 1)); } }
}
test tcTwoCommitsFailedSync [main=TTwoCommitsFailedSync]: { TTwoCommitsFailedSync, Cluster };
machine TThreeCommits {
  start state S { entry { new Cluster(Faults(CatchUpNowhere(AlsoCommit(AlsoCommit(AsDesigned(), 1), 1)), 2, 0, 0, 0)); } }
}
test tcThreeCommits [main=TThreeCommits]: { TThreeCommits, Cluster };
machine TThreeCommitsRestart {
  start state S { entry { new Cluster(Faults(CatchUpNowhere(AlsoCommit(AlsoCommit(AsDesigned(), 1), 1)), 0, 0, 1, 0)); } }
}
test tcThreeCommitsRestart [main=TThreeCommitsRestart]: { TThreeCommitsRestart, Cluster };
machine TConflictRestart {
  start state S { entry { new Cluster(Conflicts(Faults(AlsoCommit(AsDesigned(), 1), 0, 0, 1, 0))); } }
}
test tcConflictRestart [main=TConflictRestart]: { TConflictRestart, Cluster };
machine TTwoCatchUps {
  start state S { entry { new Cluster(AlsoCatchUp(Faults(AsDesigned(), 2, 0, 0, 0), 1)); } }
}
test tcTwoCatchUps [main=TTwoCatchUps]: { TTwoCatchUps, Cluster };
machine TUnsettledUnknown {
  start state S { entry { new Cluster(Forgets(Faults(CatchUpNowhere(AlsoCommit(AlsoCommit(AsDesigned(), 1), 1)), 2, 0, 0, 0), 0)); } }
}
test tcUnsettledUnknown [main=TUnsettledUnknown]: { TUnsettledUnknown, Cluster };
machine TUnsettledUnknownThrown {
  start state S { entry { new Cluster(Forgets(Faults(CatchUpNowhere(AlsoCommit(AlsoCommit(AsDesigned(), 1), 1)), 0, 1, 0, 1), 0)); } }
}
test tcUnsettledUnknownThrown [main=TUnsettledUnknownThrown]: { TUnsettledUnknownThrown, Cluster };
machine TForgetsWithCatchUp {
  start state S { entry { new Cluster(Forgets(Faults(AlsoCommit(AsDesigned(), 1), 2, 0, 0, 0), 0)); } }
}
test tcForgetsWithCatchUp [main=TForgetsWithCatchUp]: { TForgetsWithCatchUp, Cluster };
machine TLeaderReplaced {
  start state S { entry { new Cluster(Replaced(Faults(AsDesigned(), 2, 1, 0, 0))); } }
}
test tcLeaderReplaced [main=TLeaderReplaced]: { TLeaderReplaced, Cluster };
machine TLeaderReplacedFailedSync {
  start state S { entry { new Cluster(Replaced(Faults(AsDesigned(), 1, 0, 1, 1))); } }
}
test tcLeaderReplacedFailedSync [main=TLeaderReplacedFailedSync]: { TLeaderReplacedFailedSync, Cluster };
machine TSettleRefuses {
  start state S { entry { new Cluster(Break(Faults(AsDesigned(), 1, 1, 1, 0), SettleRefuses)); } }
}
test tcSettleRefuses [main=TSettleRefuses]: { TSettleRefuses, Cluster };
machine TLargerThreeNodes {
  start state S { entry { new Cluster(Faults(Larger(AsDesigned()), 4, 2, 2, 2)); } }
}
test tcLargerThreeNodes [main=TLargerThreeNodes]: { TLargerThreeNodes, Cluster };
machine TLargerOneNode {
  start state S { entry { new Cluster(Faults(Conflicts(AlsoCatchUp(AlsoCommit(AlsoCommit(AsDesigned(), 1), 1), 1)), 4, 1, 1, 1)); } }
}
test tcLargerOneNode [main=TLargerOneNode]: { TLargerOneNode, Cluster };
machine TLargerFinds {
  start state S { entry { new Cluster(Break(Only(Faults(Larger(AsDesigned()), 4, 2, 2, 2), "O7"), OpenNamesNothing)); } }
}
test tcLargerFinds [main=TLargerFinds]: { TLargerFinds, Cluster };
machine TLargerReplaced {
  start state S { entry { new Cluster(Replaced(Faults(AlsoCatchUp(AlsoCatchUp(AlsoCommit(AlsoCommit(AsDesigned(), 1), 2), 1), 2), 4, 2, 1, 2))); } }
}
test tcLargerReplaced [main=TLargerReplaced]: { TLargerReplaced, Cluster };

// Mutants: the outcome of a commit
machine TLostIsConflict {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O1"), LostIsConflict)); } }
}
test tcLostIsConflict [main=TLostIsConflict]: { TLostIsConflict, Cluster };
machine TPlanSentAgain {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O2"), PlanSentAgain)); } }
}
test tcPlanSentAgain [main=TPlanSentAgain]: { TPlanSentAgain, Cluster };
machine TThrowIsNotApplied {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 0, 0, 0, 1), "O1"), ThrowIsNotApplied)); } }
}
test tcThrowIsNotApplied [main=TThrowIsNotApplied]: { TThrowIsNotApplied, Cluster };
machine TDegradedTakesPlan {
  start state S { entry { new Cluster(Break(Only(Faults(AlsoCommit(AsDesigned(), 1), 0, 0, 0, 1), "O7"), DegradedTakesPlan)); } }
}
test tcDegradedTakesPlan [main=TDegradedTakesPlan]: { TDegradedTakesPlan, Cluster };
machine THereWithoutWait {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 0, 0, 0, 0), "O3"), HereWithoutWait)); } }
}
test tcHereWithoutWait [main=THereWithoutWait]: { THereWithoutWait, Cluster };
machine THereFalseIsNotApplied {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O1"), HereFalseIsNotApplied)); } }
}
test tcHereFalseIsNotApplied [main=THereFalseIsNotApplied]: { THereFalseIsNotApplied, Cluster };
machine TAnswerBeforeSync {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 0, 0, 1, 0), "O3"), AnswerBeforeSync)); } }
}
test tcAnswerBeforeSync [main=TAnswerBeforeSync]: { TAnswerBeforeSync, Cluster };
machine TConflictWithoutWait {
  start state S { entry { new Cluster(Break(Only(Conflicts(Faults(AlsoCommit(AsDesigned(), 0), 0, 0, 0, 0)), "O9"), ConflictWithoutWait)); } }
}
test tcConflictWithoutWait [main=TConflictWithoutWait]: { TConflictWithoutWait, Cluster };
machine TConflictPositionFirst {
  start state S { entry { new Cluster(Break(Only(Conflicts(Faults(AlsoCommit(AsDesigned(), 0), 0, 0, 0, 0)), "O9"), ConflictPositionFirst)); } }
}
test tcConflictPositionFirst [main=TConflictPositionFirst]: { TConflictPositionFirst, Cluster };
machine TConflictWithUnpublished {
  start state S { entry { new Cluster(Break(Only(Conflicts(Faults(AlsoCommit(AsDesigned(), 0), 0, 0, 0, 0)), "O9"), ConflictWithUnpublished)); } }
}
test tcConflictWithUnpublished [main=TConflictWithUnpublished]: { TConflictWithUnpublished, Cluster };

// Mutants: SETTLE and the numbers
machine TSettleForgets {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O1"), SettleForgets)); } }
}
test tcSettleForgets [main=TSettleForgets]: { TSettleForgets, Cluster };
machine TNumberAboveLowestForgotten {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O1"), NumberAboveLowestForgotten)); } }
}
test tcNumberAboveLowestForgotten [main=TNumberAboveLowestForgotten]: { TNumberAboveLowestForgotten, Cluster };
machine TNumberAboveLowestForgottenTwo {
  start state S { entry { new Cluster(Break(Only(Faults(AlsoCommit(AsDesigned(), 1), 2, 0, 0, 0), "O1"), NumberAboveLowestForgotten)); } }
}
test tcNumberAboveLowestForgottenTwo [main=TNumberAboveLowestForgottenTwo]: { TNumberAboveLowestForgottenTwo, Cluster };
machine TLowerNumberTaken {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O1"), LowerNumberTaken)); } }
}
test tcLowerNumberTaken [main=TLowerNumberTaken]: { TLowerNumberTaken, Cluster };
machine TOlderNumberLowers {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O1"), OlderNumberLowers)); } }
}
test tcOlderNumberLowers [main=TOlderNumberLowers]: { TOlderNumberLowers, Cluster };
machine TOtherSessionsNumber {
  start state S { entry { new Cluster(Break(Only(Faults(AlsoCommit(AsDesigned(), 1), 2, 0, 1, 0), "O7"), OtherSessionsNumber)); } }
}
test tcOtherSessionsNumber [main=TOtherSessionsNumber]: { TOtherSessionsNumber, Cluster };
machine TLowestBeforeRunning {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O4"), LowestBeforeRunning)); } }
}
test tcLowestBeforeRunning [main=TLowestBeforeRunning]: { TLowestBeforeRunning, Cluster };
machine TUnknownHoldsLowest {
  start state S { entry { new Cluster(Break(Forgets(Only(Faults(CatchUpNowhere(AlsoCommit(AlsoCommit(AsDesigned(), 1), 1)), 1, 0, 0, 0), "O10"), 2), UnknownHoldsLowest)); } }
}
test tcUnknownHoldsLowest [main=TUnknownHoldsLowest]: { TUnknownHoldsLowest, Cluster };
machine TPassedWhileRunningIsKept {
  start state S { entry { new Cluster(Break(Forgets(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O10"), 0), PassedWhileRunningIsKept)); } }
}
test tcPassedWhileRunningIsKept [main=TPassedWhileRunningIsKept]: { TPassedWhileRunningIsKept, Cluster };
machine TInFlightIsDone {
  start state S { entry { new Cluster(Break(Only(Faults(AlsoCommit(AsDesigned(), 1), 1, 0, 0, 0), "O7"), InFlightIsDone)); } }
}
test tcInFlightIsDone [main=TInFlightIsDone]: { TInFlightIsDone, Cluster };
machine TUnsentLeftOut {
  start state S { entry { new Cluster(Break(Only(Faults(AlsoCommit(AsDesigned(), 1), 1, 0, 0, 0), "O7"), UnsentLeftOut)); } }
}
test tcUnsentLeftOut [main=TUnsentLeftOut]: { TUnsentLeftOut, Cluster };
machine TOutcomeDroppedWhenAnswered {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O7"), OutcomeDroppedWhenAnswered)); } }
}
test tcOutcomeDroppedWhenAnswered [main=TOutcomeDroppedWhenAnswered]: { TOutcomeDroppedWhenAnswered, Cluster };
machine TSettleIgnoresRunning {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O1"), SettleIgnoresRunning)); } }
}
test tcSettleIgnoresRunning [main=TSettleIgnoresRunning]: { TSettleIgnoresRunning, Cluster };
machine TAcceptInTwoSteps {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O1"), AcceptInTwoSteps)); } }
}
test tcAcceptInTwoSteps [main=TAcceptInTwoSteps]: { TAcceptInTwoSteps, Cluster };
machine TWaitersForgotten {
  start state S { entry { new Cluster(Break(Faults(AsDesigned(), 1, 0, 0, 0), WaitersForgotten)); } }
}
test tcWaitersForgotten [main=TWaitersForgotten]: { TWaitersForgotten, Cluster };

// Mutants: sessions
machine TOpenNamesNothing {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 2, 0, 0, 0), "O7"), OpenNamesNothing)); } }
}
test tcOpenNamesNothing [main=TOpenNamesNothing]: { TOpenNamesNothing, Cluster };
machine TTwoOpensAtOnce {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O7"), TwoOpensAtOnce)); } }
}
test tcTwoOpensAtOnce [main=TTwoOpensAtOnce]: { TTwoOpensAtOnce, Cluster };
machine TRefusalHidesId {
  start state S { entry { new Cluster(Break(Faults(AsDesigned(), 0, 1, 0, 0), RefusalHidesId)); } }
}
test tcRefusalHidesId [main=TRefusalHidesId]: { TRefusalHidesId, Cluster };
machine TOpenSentAgain {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 2, 0, 1, 0), "O1"), OpenSentAgain)); } }
}
test tcOpenSentAgain [main=TOpenSentAgain]: { TOpenSentAgain, Cluster };
machine TPlanBeforeOpenAnswered {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 2, 0, 1, 0), "O4"), PlanBeforeOpenAnswered)); } }
}
test tcPlanBeforeOpenAnswered [main=TPlanBeforeOpenAnswered]: { TPlanBeforeOpenAnswered, Cluster };
machine TOpenEndsNothing {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 0, 1, 0, 0), "O4"), OpenEndsNothing)); } }
}
test tcOpenEndsNothing [main=TOpenEndsNothing]: { TOpenEndsNothing, Cluster };
machine TOpenAnswersAtOnce {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 0, 1, 0, 0), "O4"), OpenAnswersAtOnce)); } }
}
test tcOpenAnswersAtOnce [main=TOpenAnswersAtOnce]: { TOpenAnswersAtOnce, Cluster };
machine TOpenEndsWhenAnswered {
  start state S { entry { new Cluster(Break(Only(Faults(AlsoCommit(AsDesigned(), 1), 0, 1, 0, 0), "O4"), OpenEndsWhenAnswered)); } }
}
test tcOpenEndsWhenAnswered [main=TOpenEndsWhenAnswered]: { TOpenEndsWhenAnswered, Cluster };
machine TOpenWaitsForLastOnly {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 1, 0, 0), "O4"), OpenWaitsForLastOnly)); } }
}
test tcOpenWaitsForLastOnly [main=TOpenWaitsForLastOnly]: { TOpenWaitsForLastOnly, Cluster };
machine TOpenIgnoresThrowing {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 0, 1, 0, 1), "O8"), OpenIgnoresThrowing)); } }
}
test tcOpenIgnoresThrowing [main=TOpenIgnoresThrowing]: { TOpenIgnoresThrowing, Cluster };
machine TUnknownSessionTakesPlan {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 1, 0), "O1"), UnknownSessionTakesPlan)); } }
}
test tcUnknownSessionTakesPlan [main=TUnknownSessionTakesPlan]: { TUnknownSessionTakesPlan, Cluster };
machine TUnknownSessionSaysNotApplied {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 1, 0), "O1"), UnknownSessionSaysNotApplied)); } }
}
test tcUnknownSessionSaysNotApplied [main=TUnknownSessionSaysNotApplied]: { TUnknownSessionSaysNotApplied, Cluster };
machine TNotLeaderSaysNotApplied {
  start state S { entry { new Cluster(Break(Only(Replaced(Faults(AsDesigned(), 1, 0, 0, 0)), "O1"), NotLeaderSaysNotApplied)); } }
}
test tcNotLeaderSaysNotApplied [main=TNotLeaderSaysNotApplied]: { TNotLeaderSaysNotApplied, Cluster };
machine TAnyRefusalReplaces {
  start state S { entry { new Cluster(Break(Only(Faults(AlsoCommit(AsDesigned(), 1), 1, 0, 1, 0), "O7"), AnyRefusalReplaces)); } }
}
test tcAnyRefusalReplaces [main=TAnyRefusalReplaces]: { TAnyRefusalReplaces, Cluster };
machine TAnyUnknownReplaces {
  start state S { entry { new Cluster(Break(Only(Faults(AlsoCommit(AsDesigned(), 1), 1, 0, 0, 1), "O7"), AnyUnknownReplaces)); } }
}
test tcAnyUnknownReplaces [main=TAnyUnknownReplaces]: { TAnyUnknownReplaces, Cluster };

// Mutants: catch_up()
machine TRunningCatchUpCounts {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O4"), RunningCatchUpCounts)); } }
}
test tcRunningCatchUpCounts [main=TRunningCatchUpCounts]: { TRunningCatchUpCounts, Cluster };
machine TEarlierPositionCounts {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 0, 1, 0, 0), "O4"), RunningCatchUpCounts)); } }
}
test tcEarlierPositionCounts [main=TEarlierPositionCounts]: { TEarlierPositionCounts, Cluster };
machine TCatchUpWithoutSession {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 0, 1, 0, 0), "O4"), CatchUpWithoutSession)); } }
}
test tcCatchUpWithoutSession [main=TCatchUpWithoutSession]: { TCatchUpWithoutSession, Cluster };
machine TCatchUpWithoutSettle {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O4"), CatchUpWithoutSettle)); } }
}
test tcCatchUpWithoutSettle [main=TCatchUpWithoutSettle]: { TCatchUpWithoutSettle, Cluster };
machine TCatchUpSettlesAll {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 2, 0, 0, 0), "O7"), CatchUpSettlesAll)); } }
}
test tcCatchUpSettlesAll [main=TCatchUpSettlesAll]: { TCatchUpSettlesAll, Cluster };
machine TAskBeforeSettle {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O4"), AskBeforeSettle)); } }
}
test tcAskBeforeSettle [main=TAskBeforeSettle]: { TAskBeforeSettle, Cluster };
machine TAskAnyLeader {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 0, 0, 0, 1), "O4"), AskAnyLeader)); } }
}
test tcAskAnyLeader [main=TAskAnyLeader]: { TAskAnyLeader, Cluster };
machine TPositionFirst {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 1, 0, 0, 1), "O4"), PositionFirst)); } }
}
test tcPositionFirst [main=TPositionFirst]: { TPositionFirst, Cluster };
machine TCatchUpWithoutWait {
  start state S { entry { new Cluster(Break(Only(Faults(AsDesigned(), 0, 0, 0, 0), "O5"), CatchUpWithoutWait)); } }
}
test tcCatchUpWithoutWait [main=TCatchUpWithoutWait]: { TCatchUpWithoutWait, Cluster };

// Second line of defence: nothing breaks without these rules until another one goes too
machine TAskInAnySession {
  start state S { entry { new Cluster(Break(Faults(AsDesigned(), 1, 1, 1, 0), AskInAnySession)); } }
}
test tcAskInAnySession [main=TAskInAnySession]: { TAskInAnySession, Cluster };
machine TAskInAnySessionOpenNamesNothing {
  start state S { entry { new Cluster(Break(Break(Only(Faults(AsDesigned(), 2, 0, 0, 0), "O4"), AskInAnySession), OpenNamesNothing)); } }
}
test tcAskInAnySessionOpenNamesNothing [main=TAskInAnySessionOpenNamesNothing]: { TAskInAnySessionOpenNamesNothing, Cluster };
machine TAnsweredNumberReleased {
  start state S { entry { new Cluster(Break(Faults(AsDesigned(), 3, 0, 0, 0), AnsweredNumberReleased)); } }
}
test tcAnsweredNumberReleased [main=TAnsweredNumberReleased]: { TAnsweredNumberReleased, Cluster };
machine TAnsweredNumberReleasedTransportDeliversTwice {
  start state S { entry { new Cluster(Break(Break(Only(Faults(AsDesigned(), 1, 0, 0, 0), "O2"), AnsweredNumberReleased), TransportDeliversTwice)); } }
}
test tcAnsweredNumberReleasedTransportDeliversTwice [main=TAnsweredNumberReleasedTransportDeliversTwice]: { TAnsweredNumberReleasedTransportDeliversTwice, Cluster };
machine TTransportDeliversTwice {
  start state S { entry { new Cluster(Break(Faults(AsDesigned(), 1, 0, 1, 0), TransportDeliversTwice)); } }
}
test tcTransportDeliversTwice [main=TTransportDeliversTwice]: { TTransportDeliversTwice, Cluster };
machine TEndedSessionSaysNotApplied {
  start state S { entry { new Cluster(Break(Faults(AsDesigned(), 2, 1, 0, 0), EndedSessionSaysNotApplied)); } }
}
test tcEndedSessionSaysNotApplied [main=TEndedSessionSaysNotApplied]: { TEndedSessionSaysNotApplied, Cluster };
machine TEndedSessionSaysNotAppliedOpenNamesNothing {
  start state S { entry { new Cluster(Break(Break(Only(Faults(AsDesigned(), 2, 0, 0, 0), "O1"), EndedSessionSaysNotApplied), OpenNamesNothing)); } }
}
test tcEndedSessionSaysNotAppliedOpenNamesNothing [main=TEndedSessionSaysNotAppliedOpenNamesNothing]: { TEndedSessionSaysNotAppliedOpenNamesNothing, Cluster };
machine TRunningNumberTaken {
  start state S { entry { new Cluster(Break(Faults(AsDesigned(), 2, 0, 1, 0), RunningNumberTaken)); } }
}
test tcRunningNumberTaken [main=TRunningNumberTaken]: { TRunningNumberTaken, Cluster };
machine TRunningNumberTakenTransportDeliversTwice {
  start state S { entry { new Cluster(Break(Break(Only(Faults(AsDesigned(), 0, 0, 0, 0), "O2"), RunningNumberTaken), TransportDeliversTwice)); } }
}
test tcRunningNumberTakenTransportDeliversTwice [main=TRunningNumberTakenTransportDeliversTwice]: { TRunningNumberTakenTransportDeliversTwice, Cluster };
machine TLetGoSaysNotApplied {
  start state S { entry { new Cluster(Break(AlsoCatchUp(Faults(AsDesigned(), 2, 0, 0, 0), 1), LetGoSaysNotApplied)); } }
}
test tcLetGoSaysNotApplied [main=TLetGoSaysNotApplied]: { TLetGoSaysNotApplied, Cluster };
machine TLetGoSaysNotAppliedCatchUpSettlesAll {
  start state S { entry { new Cluster(Break(Break(Only(Faults(AsDesigned(), 2, 0, 0, 0), "O1"), LetGoSaysNotApplied), CatchUpSettlesAll)); } }
}
test tcLetGoSaysNotAppliedCatchUpSettlesAll [main=TLetGoSaysNotAppliedCatchUpSettlesAll]: { TLetGoSaysNotAppliedCatchUpSettlesAll, Cluster };

// The operator breaks "an id belongs to one running process": nodes 1 and 2 are two processes under one id
machine TOneIdNeedlessUnknown {
  start state S { entry { new Cluster(Only(OneId(Faults(AlsoCommit(AsDesigned(), 2), 1, 0, 0, 0), 3), "O7")); } }
}
test tcOneIdNeedlessUnknown [main=TOneIdNeedlessUnknown]: { TOneIdNeedlessUnknown, Cluster };
machine TOneIdWithoutEnd {
  start state S { entry { new Cluster(Only(OneId(Faults(AlsoCatchUp(AlsoCommit(AsDesigned(), 2), 2), 0, 0, 0, 0), 0), "O1")); } }
}
test tcOneIdWithoutEnd [main=TOneIdWithoutEnd]: { TOneIdWithoutEnd, Cluster };
machine TOneIdSafe {
  start state S { entry { new Cluster(Without(OneId(Faults(AlsoCommit(AsDesigned(), 2), 1, 0, 0, 0), 3), "O7")); } }
}
test tcOneIdSafe [main=TOneIdSafe]: { TOneIdSafe, Cluster };

// The model reaches each situation: these deny it
machine TReachPlanAfterSettle {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "plan after its SETTLE")); } }
}
test tcReachPlanAfterSettle [main=TReachPlanAfterSettle]: { TReachPlanAfterSettle, Cluster };
machine TReachPlanBelowLowest {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "plan below the lowest number")); } }
}
test tcReachPlanBelowLowest [main=TReachPlanBelowLowest]: { TReachPlanBelowLowest, Cluster };
machine TReachOlderNumber {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "a lowest number older than one received before")); } }
}
test tcReachOlderNumber [main=TReachOlderNumber]: { TReachOlderNumber, Cluster };
machine TReachPlanRunning {
  start state S { entry { new Cluster(Deny(Break(Faults(AsDesigned(), 0, 0, 0, 0), TransportDeliversTwice), "plan whose number is running")); } }
}
test tcReachPlanRunning [main=TReachPlanRunning]: { TReachPlanRunning, Cluster };
machine TReachPlanAfterNewerSession {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 1, 0, 0), "plan after a newer session")); } }
}
test tcReachPlanAfterNewerSession [main=TReachPlanAfterNewerSession]: { TReachPlanAfterNewerSession, Cluster };
machine TReachPlanAfterRestart {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 1, 0), "plan after a leader restart")); } }
}
test tcReachPlanAfterRestart [main=TReachPlanAfterRestart]: { TReachPlanAfterRestart, Cluster };
machine TReachPlanDegraded {
  start state S { entry { new Cluster(Deny(Faults(AlsoCommit(AsDesigned(), 1), 0, 0, 0, 1), "plan refused by a degraded leader")); } }
}
test tcReachPlanDegraded [main=TReachPlanDegraded]: { TReachPlanDegraded, Cluster };
machine TReachSettleRunning {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "SETTLE finds the request running")); } }
}
test tcReachSettleRunning [main=TReachSettleRunning]: { TReachSettleRunning, Cluster };
machine TReachLostReplyApplied {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "lost reply of a write that was applied")); } }
}
test tcReachLostReplyApplied [main=TReachLostReplyApplied]: { TReachLostReplyApplied, Cluster };
machine TReachConflictWaits {
  start state S { entry { new Cluster(Deny(Conflicts(Faults(AlsoCommit(AsDesigned(), 0), 0, 0, 0, 0)), "Conflict waits for what refused the plan")); } }
}
test tcReachConflictWaits [main=TReachConflictWaits]: { TReachConflictWaits, Cluster };
machine TReachNotHere {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "here = false")); } }
}
test tcReachNotHere [main=TReachNotHere]: { TReachNotHere, Cluster };
machine TReachSettleAgain {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 2, 0, 0, 0), "SETTLE sent again")); } }
}
test tcReachSettleAgain [main=TReachSettleAgain]: { TReachSettleAgain, Cluster };
machine TReachSettleAfterRestart {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 1, 0), "SETTLE after a leader restart")); } }
}
test tcReachSettleAfterRestart [main=TReachSettleAfterRestart]: { TReachSettleAfterRestart, Cluster };
machine TReachSettleAfterReplaced {
  start state S { entry { new Cluster(Deny(Replaced(Faults(AsDesigned(), 1, 0, 0, 0)), "SETTLE at a leader that was replaced")); } }
}
test tcReachSettleAfterReplaced [main=TReachSettleAfterReplaced]: { TReachSettleAfterReplaced, Cluster };
machine TReachSettleAfterLetGo {
  start state S { entry { new Cluster(Deny(AlsoCatchUp(Faults(AsDesigned(), 1, 0, 0, 0), 1), "SETTLE after its outcome was let go")); } }
}
test tcReachSettleAfterLetGo [main=TReachSettleAfterLetGo]: { TReachSettleAfterLetGo, Cluster };
machine TReachSettleBelowLowest {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "SETTLE below the lowest number")); } }
}
test tcReachSettleBelowLowest [main=TReachSettleBelowLowest]: { TReachSettleBelowLowest, Cluster };
machine TReachSettleBelowLowestRunning {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "SETTLE below the lowest number finds the request running")); } }
}
test tcReachSettleBelowLowestRunning [main=TReachSettleBelowLowestRunning]: { TReachSettleBelowLowestRunning, Cluster };
machine TReachSettleClosed {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 2, 1, 0, 0), "SETTLE in a closed session")); } }
}
test tcReachSettleClosed [main=TReachSettleClosed]: { TReachSettleClosed, Cluster };
machine TReachOpenRunning {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 1, 0, 0), "OPEN finds a request running")); } }
}
test tcReachOpenRunning [main=TReachOpenRunning]: { TReachOpenRunning, Cluster };
machine TReachOpenLost {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "answer to an OPEN lost")); } }
}
test tcReachOpenLost [main=TReachOpenLost]: { TReachOpenLost, Cluster };
machine TReachLateOpenSame {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "OPEN after a later one of its process")); } }
}
test tcReachLateOpenSame [main=TReachLateOpenSame]: { TReachLateOpenSame, Cluster };
machine TReachLateOpenOld {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 1, 0, 0), "OPEN after one of a later process")); } }
}
test tcReachLateOpenOld [main=TReachLateOpenOld]: { TReachLateOpenOld, Cluster };
machine TReachOpenRefused {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 1, 0, 0), "OPEN refused, it names another session")); } }
}
test tcReachOpenRefused [main=TReachOpenRefused]: { TReachOpenRefused, Cluster };
machine TReachQuestionRefused {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 1, 0), "question refused, its session is not open")); } }
}
test tcReachQuestionRefused [main=TReachQuestionRefused]: { TReachQuestionRefused, Cluster };
machine TReachCatchUpUnknown {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 1, 0), "SETTLE of catch_up answered Unknown")); } }
}
test tcReachCatchUpUnknown [main=TReachCatchUpUnknown]: { TReachCatchUpUnknown, Cluster };
machine TReachCatchUpRacing {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 0, 0, 0), "catch_up succeeds while a commit runs")); } }
}
test tcReachCatchUpRacing [main=TReachCatchUpRacing]: { TReachCatchUpRacing, Cluster };
machine TReachUnknownRacing {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "Unknown returned while catch_up runs")); } }
}
test tcReachUnknownRacing [main=TReachUnknownRacing]: { TReachUnknownRacing, Cluster };
machine TReachPositionKept {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 1, 0, 0), "position of catch_up kept over a restart of the node")); } }
}
test tcReachPositionKept [main=TReachPositionKept]: { TReachPositionKept, Cluster };
machine TReachCatchUpRefused {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 0, 0, 1), "catch_up refused by a degraded leader")); } }
}
test tcReachCatchUpRefused [main=TReachCatchUpRefused]: { TReachCatchUpRefused, Cluster };
machine TReachOtherNode {
  start state S { entry { new Cluster(Deny(Commit(Faults(AsDesigned(), 0, 0, 0, 0), 2), "catch_up holds a write of another node")); } }
}
test tcReachOtherNode [main=TReachOtherNode]: { TReachOtherNode, Cluster };
machine TReachPresent {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "Unknown, then present")); } }
}
test tcReachPresent [main=TReachPresent]: { TReachPresent, Cluster };
machine TReachAbsent {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 1, 0, 0, 0), "Unknown, then absent")); } }
}
test tcReachAbsent [main=TReachAbsent]: { TReachAbsent, Cluster };
machine TReachResumeKeeps {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 0, 0, 1), "resume() keeps a thrown write")); } }
}
test tcReachResumeKeeps [main=TReachResumeKeeps]: { TReachResumeKeeps, Cluster };
machine TReachResumeCuts {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 0, 0, 1), "resume() cuts a thrown write")); } }
}
test tcReachResumeCuts [main=TReachResumeCuts]: { TReachResumeCuts, Cluster };
machine TReachResumeKeepsOld {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 1, 0, 1), "resume() keeps a write of an ended session, after the OPEN was answered")); } }
}
test tcReachResumeKeepsOld [main=TReachResumeKeepsOld]: { TReachResumeKeepsOld, Cluster };
machine TReachRestartKeeps {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 0, 1, 0), "write in flight kept by a leader restart")); } }
}
test tcReachRestartKeeps [main=TReachRestartKeeps]: { TReachRestartKeeps, Cluster };
machine TReachRestartCuts {
  start state S { entry { new Cluster(Deny(Faults(AsDesigned(), 0, 0, 1, 0), "write in flight cut by a leader restart")); } }
}
test tcReachRestartCuts [main=TReachRestartCuts]: { TReachRestartCuts, Cluster };

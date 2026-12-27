// SPDX-License-Identifier: MIT
// One machine per test case; checks.txt says what each shows.

// Following the leader, and vacuum
machine TFollowing { start state S { entry { new Cluster(NeverBelow(Following())); } } }
test tcFollowing [main=TFollowing]: {TFollowing, Cluster};
machine TInFlight { start state S { entry { new Cluster(NeverBelow(InFlight())); } } }
test tcInFlight [main=TInFlight]: {TInFlight, Cluster};
machine TPlans { start state S { entry { new Cluster(Plans()); } } }
test tcPlans [main=TPlans]: {TPlans, Cluster};
machine TOldConfiguration { start state S { entry { new Cluster(OneHistory(OldConfiguration())); } } }
test tcOldConfiguration [main=TOldConfiguration]: {TOldConfiguration, Cluster};
machine TRestored { start state S { entry { new Cluster(Restored()); } } }
test tcRestored [main=TRestored]: {TRestored, Cluster};
machine TSilentMemberIgnored { start state S { entry { new Cluster(With(Following(), SILENT_IGNORED)); } } }
test tcSilentMemberIgnored [main=TSilentMemberIgnored]: {TSilentMemberIgnored, Cluster};
machine TLeaderVacuumsFreely { start state S { entry { new Cluster(With(Following(), LEADER_VACUUMS_FREELY)); } } }
test tcLeaderVacuumsFreely [main=TLeaderVacuumsFreely]: {TLeaderVacuumsFreely, Cluster};
machine TLeaderSendsItsOwn { start state S { entry { new Cluster(With(BehindReplace(), LEADER_SENDS_ITS_OWN)); } } }
test tcLeaderSendsItsOwn [main=TLeaderSendsItsOwn]: {TLeaderSendsItsOwn, Cluster};
machine TReportsUnsynced { start state S { entry { new Cluster(With(ReportLost(), REPORTS_UNSYNCED)); } } }
test tcReportsUnsynced [main=TReportsUnsynced]: {TReportsUnsynced, Cluster};
machine TLowerServed { start state S { entry { new Cluster(With(Restored(), LOWER_SERVED)); } } }
test tcLowerServed [main=TLowerServed]: {TLowerServed, Cluster};
machine TRestoredThenRestart { start state S { entry { new Cluster(RestoredThenRestart()); } } }
test tcRestoredThenRestart [main=TRestoredThenRestart]: {TRestoredThenRestart, Cluster};
machine THighestDropped { start state S { entry { new Cluster(With(DeleteLast(), VACUUM_DROPS_HIGHEST)); } } }
test tcHighestDropped [main=THighestDropped]: {THighestDropped, Cluster};
machine TAnyoneAnswers { start state S { entry { new Cluster(With(AsksTheOldLeader(NAME_LEADER), ANYONE_ANSWERS)); } } }
test tcAnyoneAnswers [main=TAnyoneAnswers]: {TAnyoneAnswers, Cluster};
machine TNoAheadCheck { start state S { entry { new Cluster(Without(Replacing(), NO_AHEAD_CHECK)); } } }
test tcNoAheadCheck [main=TNoAheadCheck]: {TNoAheadCheck, Cluster};
machine TNoMarkerCheck { start state S { entry { new Cluster(Without(Replacing(), NO_MARKER_CHECK)); } } }
test tcNoMarkerCheck [main=TNoMarkerCheck]: {TNoMarkerCheck, Cluster};
machine TTombstoneDropped { start state S { entry { new Cluster(Deny(Following(), "tombstone dropped")); } } }
test tcTombstoneDropped [main=TTombstoneDropped]: {TTombstoneDropped, Cluster};
machine TFollowerAsked { start state S { entry { new Cluster(Deny(OldConfiguration(), "a node that does not lead is asked")); } } }
test tcFollowerAsked [main=TFollowerAsked]: {TFollowerAsked, Cluster};

// Retention when the leader is replaced
machine TBehind { start state S { entry { new Cluster(OneHistory(BehindReplace())); } } }
test tcBehind [main=TBehind]: {TBehind, Cluster};
machine TBehindTwice { start state S { entry { new Cluster(OneHistory(NeverBelow(BehindReplaceTwice()))); } } }
test tcBehindTwice [main=TBehindTwice]: {TBehindTwice, Cluster};
machine TForked { start state S { entry { new Cluster(OneHistory(Forked())); } } }
test tcForked [main=TForked]: {TForked, Cluster};
machine TFollowerVacuumsFreely { start state S { entry { new Cluster(With(BehindReplaceOnce(), FOLLOWER_VACUUMS_FREELY)); } } }
test tcFollowerVacuumsFreely [main=TFollowerVacuumsFreely]: {TFollowerVacuumsFreely, Cluster};
machine TFollowerFreeAtFirst { start state S { entry { new Cluster(With(BehindReplaceOnce(), FOLLOWER_FREE_AT_FIRST)); } } }
test tcFollowerFreeAtFirst [main=TFollowerFreeAtFirst]: {TFollowerFreeAtFirst, Cluster};
machine TRefusedPullCounts { start state S { entry { new Cluster(With(With(Forked(), REFUSED_COUNTS), OLD_COUNT_KEPT)); } } }
test tcRefusedPullCounts [main=TRefusedPullCounts]: {TRefusedPullCounts, Cluster};

// Copying the database to a node
machine TCopying { start state S { entry { new Cluster(OneHistory(NeverBelow(Copying()))); } } }
test tcCopying [main=TCopying]: {TCopying, Cluster};
machine TLeaderDiskLost { start state S { entry { new Cluster(OneHistory(LeaderDiskLost())); } } }
test tcLeaderDiskLost [main=TLeaderDiskLost]: {TLeaderDiskLost, Cluster};
machine TTwoToCopy { start state S { entry { new Cluster(TwoToCopy()); } } }
test tcTwoToCopy [main=TTwoToCopy]: {TTwoToCopy, Cluster};
machine TCopyKeepsFiles { start state S { entry { new Cluster(With(CopyFromTwo(), COPY_KEEPS_FILES)); } } }
test tcCopyKeepsFiles [main=TCopyKeepsFiles]: {TCopyKeepsFiles, Cluster};
machine TCopyOpensEarly { start state S { entry { new Cluster(With(Copying(), COPY_OPENS_EARLY)); } } }
test tcCopyOpensEarly [main=TCopyOpensEarly]: {TCopyOpensEarly, Cluster};
machine TCopiedAtOnce { start state S { entry { new Cluster(Without(TwoToCopy(), COPIED_AT_ONCE)); } } }
test tcCopiedAtOnce [main=TCopiedAtOnce]: {TCopiedAtOnce, Cluster};
machine TRemovedInStep3 { start state S { entry { new Cluster(Without(TwoToCopy(), REMOVED_IN_STEP_3)); } } }
test tcRemovedInStep3 [main=TRemovedInStep3]: {TRemovedInStep3, Cluster};
machine TInitializeOption { start state S { entry { new Cluster(With(LeaderDiskLost(), INITIALIZE_OPTION)); } } }
test tcInitializeOption [main=TInitializeOption]: {TInitializeOption, Cluster};
machine TCopyGivenUp { start state S { entry { new Cluster(Deny(Copying(), "copy given up")); } } }
test tcCopyGivenUp [main=TCopyGivenUp]: {TCopyGivenUp, Cluster};
machine TOldCount { start state S { entry { new Cluster(Deny(Copying(), "copied again under an old count")); } } }
test tcOldCount [main=TOldCount]: {TOldCount, Cluster};

// Members
machine TRemoving { start state S { entry { new Cluster(OneHistory(NeverBelow(Removing()))); } } }
test tcRemoving [main=TRemoving]: {TRemoving, Cluster};
machine TRemovingTwice { start state S { entry { new Cluster(OneHistory(RemovingTwice())); } } }
test tcRemovingTwice [main=TRemovingTwice]: {TRemovingTwice, Cluster};
machine TReturning { start state S { entry { new Cluster(Returning()); } } }
test tcReturning [main=TReturning]: {TReturning, Cluster};
machine TReturningOverlap { start state S { entry { new Cluster(With(Returning(), LISTS_OVERLAP)); } } }
test tcReturningOverlap [main=TReturningOverlap]: {TReturningOverlap, Cluster};
machine TReturningReplaced { start state S { entry { new Cluster(OneHistory(NeverBelow(ReturningReplaced()))); } } }
test tcReturningReplaced [main=TReturningReplaced]: {TReturningReplaced, Cluster};
machine TAdding { start state S { entry { new Cluster(OneHistory(NeverBelow(Adding()))); } } }
test tcAdding [main=TAdding]: {TAdding, Cluster};
machine TRemoveOld { start state S { entry { new Cluster(OneHistory(RemovingTheOldLeader())); } } }
test tcRemoveOld [main=TRemoveOld]: {TRemoveOld, Cluster};
machine TNoListCheck { start state S { entry { new Cluster(With(RemovalHalfDone(), NO_LIST_CHECK)); } } }
test tcNoListCheck [main=TNoListCheck]: {TNoListCheck, Cluster};
machine TListOnce { start state S { entry { new Cluster(With(RemovalHalfDone(), LIST_ONCE)); } } }
test tcListOnce [main=TListOnce]: {TListOnce, Cluster};
machine TOutsiderServed { start state S { entry { new Cluster(With(Removing(), OUTSIDER_SERVED)); } } }
test tcOutsiderServed [main=TOutsiderServed]: {TOutsiderServed, Cluster};
machine TOldDirectoryReturns { start state S { entry { new Cluster(ReturnsAsItWas()); } } }
test tcOldDirectoryReturns [main=TOldDirectoryReturns]: {TOldDirectoryReturns, Cluster};
machine TNewNodeNotCounted { start state S { entry { new Cluster(With(AddingOnce(), SILENT_IGNORED)); } } }
test tcNewNodeNotCounted [main=TNewNodeNotCounted]: {TNewNodeNotCounted, Cluster};
machine TOutsiderRefused { start state S { entry { new Cluster(Deny(Removing(), "outsider refused")); } } }
test tcOutsiderRefused [main=TOutsiderRefused]: {TOutsiderRefused, Cluster};

// Replacing the leader by hand: the text
machine TReplacing { start state S { entry { new Cluster(Replacing()); } } }
test tcReplacing [main=TReplacing]: {TReplacing, Cluster};
machine TReplacingListLost { start state S { entry { new Cluster(ListLost(Replacing())); } } }
test tcReplacingListLost [main=TReplacingListLost]: {TReplacingListLost, Cluster};
machine TNobodyPulled { start state S { entry { new Cluster(WriteNobodyPulled()); } } }
test tcNobodyPulled [main=TNobodyPulled]: {TNobodyPulled, Cluster};
machine TNobodyPulledListLost { start state S { entry { new Cluster(ListLost(WriteNobodyPulled())); } } }
test tcNobodyPulledListLost [main=TNobodyPulledListLost]: {TNobodyPulledListLost, Cluster};
machine TReplacingInFlight { start state S { entry { new Cluster(ReplacingInFlight()); } } }
test tcReplacingInFlight [main=TReplacingInFlight]: {TReplacingInFlight, Cluster};
machine THandingOver { start state S { entry { new Cluster(HandingOver()); } } }
test tcHandingOver [main=THandingOver]: {THandingOver, Cluster};
machine TInTurn { start state S { entry { new Cluster(PromotedInTurn()); } } }
test tcInTurn [main=TInTurn]: {TInTurn, Cluster};
machine TSameSequence { start state S { entry { new Cluster(SameSequence()); } } }
test tcSameSequence [main=TSameSequence]: {TSameSequence, Cluster};
machine TDiskLost { start state S { entry { new Cluster(DiskLost()); } } }
test tcDiskLost [main=TDiskLost]: {TDiskLost, Cluster};
machine TDiskLostVacuum { start state S { entry { new Cluster(NeverBelow(DiskLostVacuum())); } } }
test tcDiskLostVacuum [main=TDiskLostVacuum]: {TDiskLostVacuum, Cluster};
machine TOnlyAbandonedLeft { start state S { entry { new Cluster(OnlyAbandonedLeft()); } } }
test tcOnlyAbandonedLeft [main=TOnlyAbandonedLeft]: {TOnlyAbandonedLeft, Cluster};
machine TOnlyTheRemovedOneLeft { start state S { entry { new Cluster(OnlyTheRemovedOneLeft()); } } }
test tcOnlyTheRemovedOneLeft [main=TOnlyTheRemovedOneLeft]: {TOnlyTheRemovedOneLeft, Cluster};
machine TGivenUp { start state S { entry { new Cluster(GivenUp()); } } }
test tcGivenUp [main=TGivenUp]: {TGivenUp, Cluster};
machine TGapsElsewhere { start state S { entry { new Cluster(GapsElsewhere()); } } }
test tcGapsElsewhere [main=TGapsElsewhere]: {TGapsElsewhere, Cluster};
machine TNoMarkerYet { start state S { entry { new Cluster(NoMarkerYet()); } } }
test tcNoMarkerYet [main=TNoMarkerYet]: {TNoMarkerYet, Cluster};
machine TAbandonedNotNoted { start state S { entry { new Cluster(TwoNodesDiskFull()); } } }
test tcAbandonedNotNoted [main=TAbandonedNotNoted]: {TAbandonedNotNoted, Cluster};
machine TAbandonedNotNotedThree { start state S { entry { new Cluster(NobodyCanBePromoted()); } } }
test tcAbandonedNotNotedThree [main=TAbandonedNotNotedThree]: {TAbandonedNotNotedThree, Cluster};

// Steps 1 to 3: a rule is taken away
machine TLeaderNotStopped { start state S { entry { new Cluster(NotStopped()); } } }
test tcLeaderNotStopped [main=TLeaderNotStopped]: {TLeaderNotStopped, Cluster};
machine TOldLeaderStarts { start state S { entry { new Cluster(With(Do1(AsksTheOldLeader(START), PULL, 2), OLD_LEADER_STARTS)); } } }
test tcOldLeaderStarts [main=TOldLeaderStarts]: {TOldLeaderStarts, Cluster};
machine THandoverAtOnce { start state S { entry { new Cluster(Without(HandingOver(), HANDOVER_AT_ONCE)); } } }
test tcHandoverAtOnce [main=THandoverAtOnce]: {THandoverAtOnce, Cluster};
machine TNoRestart { start state S { entry { new Cluster(NotRestarted()); } } }
test tcNoRestart [main=TNoRestart]: {TNoRestart, Cluster};
machine TAnyNode { start state S { entry { new Cluster(LowerChosen()); } } }
test tcAnyNode [main=TAnyNode]: {TAnyNode, Cluster};
machine TTimedOutLeftOut { start state S { entry { new Cluster(Without(Replacing(), TIMED_OUT_LEFT_OUT)); } } }
test tcTimedOutLeftOut [main=TTimedOutLeftOut]: {TTimedOutLeftOut, Cluster};
machine TNoneLeftOut { start state S { entry { new Cluster(Without(NoMarkerYet(), NONE_LEFT_OUT)); } } }
test tcNoneLeftOut [main=TNoneLeftOut]: {TNoneLeftOut, Cluster};
machine TTimedOutCounts { start state S { entry { new Cluster(Do2(With(ReturnsBelow(), TIMED_OUT_COUNTS), CHOOSE, 1, PROMOTE, 1)); } } }
test tcTimedOutCounts [main=TTimedOutCounts]: {TTimedOutCounts, Cluster};
machine TNotedKept { start state S { entry { new Cluster(Do3(With(Do2(PromotedInTurn(), START, 0, START, 2), NOTED_KEPT), CHOOSE, 2, PROMOTE, 2, STOP, 0)); } } }
test tcNotedKept [main=TNotedKept]: {TNotedKept, Cluster};
machine TLowerKept { start state S { entry { new Cluster(Do2(With(TwoPromotedReturn(), LOWER_KEPT), CHOOSE, 2, PROMOTE, 2)); } } }
test tcLowerKept [main=TLowerKept]: {TLowerKept, Cluster};
machine TLatestCompared { start state S { entry { new Cluster(Do2(With(TwoPromotedReturn(), LATEST_COMPARED), CHOOSE, 2, PROMOTE, 2)); } } }
test tcLatestCompared [main=TLatestCompared]: {TLatestCompared, Cluster};
machine TNobodyElse { start state S { entry { new Cluster(Without(OnlyAbandonedLeft(), NOBODY_ELSE)); } } }
test tcNobodyElse [main=TNobodyElse]: {TNobodyElse, Cluster};
machine TOutsidersStayOut { start state S { entry { new Cluster(With(OnlyTheRemovedOneLeft(), OUTSIDERS_STAY_OUT)); } } }
test tcOutsidersStayOut [main=TOutsidersStayOut]: {TOutsidersStayOut, Cluster};
machine TNotedAsked { start state S { entry { new Cluster(With(PromotedIsBack(), NOTED_ASKED)); } } }
test tcNotedAsked [main=TNotedAsked]: {TNotedAsked, Cluster};
machine TNotedAskedLoses { start state S { entry { new Cluster(Do3(With(With(PromotedIsBack(), NOTED_ASKED), UNCOUNTED_GOES_ON), REPAIRED, 1, CHOOSE, 1, PROMOTE, 1)); } } }
test tcNotedAskedLoses [main=TNotedAskedLoses]: {TNotedAskedLoses, Cluster};
machine TNotedAskedAnywhere { start state S { entry { new Cluster(With(ListLost(WriteNobodyPulled()), NOTED_ASKED)); } } }
test tcNotedAskedAnywhere [main=TNotedAskedAnywhere]: {TNotedAskedAnywhere, Cluster};

// Step 4: a rule is taken away
machine TServesEarly { start state S { entry { new Cluster(ServesEarly()); } } }
test tcServesEarly [main=TServesEarly]: {TServesEarly, Cluster};
machine TServesEarlyLoses { start state S { entry { new Cluster(ServesEarlyLoses()); } } }
test tcServesEarlyLoses [main=TServesEarlyLoses]: {TServesEarlyLoses, Cluster};
machine TFailedCounts { start state S { entry { new Cluster(Without(WriteNobodyPulled(), FAILED_COUNTS)); } } }
test tcFailedCounts [main=TFailedCounts]: {TFailedCounts, Cluster};
machine TOldListDropped { start state S { entry { new Cluster(Do2(With(OldListNeeded(), OLD_LIST_DROPPED), CHOOSE, 0, PROMOTE, 0)); } } }
test tcOldListDropped [main=TOldListDropped]: {TOldListDropped, Cluster};
machine TNotListed { start state S { entry { new Cluster(Do3(With(OldLeaderReturns(), NOT_LISTED), RESTART_NODES, 1, CHOOSE, 0, PROMOTE, 0)); } } }
test tcNotListed [main=TNotListed]: {TNotListed, Cluster};
machine TNotListedFound { start state S { entry { new Cluster(Deny(Do2(TwoHistories(), RESTART_NODES, 1, CHOOSE, 2), "two nodes that count differ, and neither has a note")); } } }
test tcNotListedFound [main=TNotListedFound]: {TNotListedFound, Cluster};
machine TNoPairs { start state S { entry { new Cluster(Do3(With(TwoHistories(), NO_PAIRS), RESTART_NODES, 1, CHOOSE, 0, PROMOTE, 0)); } } }
test tcNoPairs [main=TNoPairs]: {TNoPairs, Cluster};
machine TWrongOneOut { start state S { entry { new Cluster(Do3(With(TwoHistories(), WRONG_ONE_OUT), RESTART_NODES, 1, CHOOSE, 0, PROMOTE, 0)); } } }
test tcWrongOneOut [main=TWrongOneOut]: {TWrongOneOut, Cluster};
machine TLastMarker { start state S { entry { new Cluster(Do1(With(OldLeaderReturns(), LAST_MARKER), RESTART_NODES, 1)); } } }
test tcLastMarker [main=TLastMarker]: {TLastMarker, Cluster};
machine TAbandonedKept { start state S { entry { new Cluster(With(LeaderNobodyFollowed(), ABANDONED_KEPT)); } } }
test tcAbandonedKept [main=TAbandonedKept]: {TAbandonedKept, Cluster};
machine TMarkerLeavesGap { start state S { entry { new Cluster(Do1(GapNotSeen(), PULL, 0)); } } }
test tcMarkerLeavesGap [main=TMarkerLeavesGap]: {TMarkerLeavesGap, Cluster};
machine TMarkerLeavesGapLeads { start state S { entry { new Cluster(Do4(GapNotSeen(), STOP, 1, RESTART_NODES, 1, CHOOSE, 0, PROMOTE, 0)); } } }
test tcMarkerLeavesGapLeads [main=TMarkerLeavesGapLeads]: {TMarkerLeavesGapLeads, Cluster};
machine TNotedAfterwards { start state S { entry { new Cluster(With(ThrowsWithMarker(), NOTED_AFTERWARDS)); } } }
test tcNotedAfterwards [main=TNotedAfterwards]: {TNotedAfterwards, Cluster};
machine TNotesKept { start state S { entry { new Cluster(Do2(Without(NotedBefore(), NOTES_KEPT), CHOOSE, 1, PROMOTE, 1)); } } }
test tcNotesKept [main=TNotesKept]: {TNotesKept, Cluster};
machine TNotesStayLoses { start state S { entry { new Cluster(Do2(With(LedBefore(), NOTES_KEPT), CHOOSE, 2, PROMOTE, 2)); } } }
test tcNotesStayLoses [main=TNotesStayLoses]: {TNotesStayLoses, Cluster};
machine TPromoteEmpty { start state S { entry { new Cluster(Do1(With(NothingToPromote(), PROMOTE_EMPTY), PROMOTE, 1)); } } }
test tcPromoteEmpty [main=TPromoteEmpty]: {TPromoteEmpty, Cluster};
machine TRepairedLeftOut { start state S { entry { new Cluster(Without(WriteNobodyPulled(), REPAIRED_LEFT_OUT)); } } }
test tcRepairedLeftOut [main=TRepairedLeftOut]: {TRepairedLeftOut, Cluster};
machine TAbandonedNoted { start state S { entry { new Cluster(With(AbandonedChosen(), ABANDONED_NOTED)); } } }
test tcAbandonedNoted [main=TAbandonedNoted]: {TAbandonedNoted, Cluster};
machine TAbandonedNotedAnywhere { start state S { entry { new Cluster(With(OnePromotionFails(DiskLost()), ABANDONED_NOTED)); } } }
test tcAbandonedNotedAnywhere [main=TAbandonedNotedAnywhere]: {TAbandonedNotedAnywhere, Cluster};

// Step 5: a rule is taken away
machine TCannotStartCounts { start state S { entry { new Cluster(Do1(With(CannotBeStarted(), FAILED_COUNTS), CHOOSE, 1)); } } }
test tcCannotStartCounts [main=TCannotStartCounts]: {TCannotStartCounts, Cluster};
machine TOldListBack { start state S { entry { new Cluster(With(CannotBeStartedAtFirst(), OLD_LIST_BACK)); } } }
test tcOldListBack [main=TOldListBack]: {TOldListBack, Cluster};
machine TOldListBackLoses { start state S { entry { new Cluster(Do2(With(With(CannotBeStartedAtFirst(), OLD_LIST_BACK), UNCOUNTED_GOES_ON), CHOOSE, 1, PROMOTE, 1)); } } }
test tcOldListBackLoses [main=TOldListBackLoses]: {TOldListBackLoses, Cluster};
machine TOldListBackAnywhere { start state S { entry { new Cluster(Without(ListLost(WriteNobodyPulled()), OLD_LIST_BACK)); } } }
test tcOldListBackAnywhere [main=TOldListBackAnywhere]: {TOldListBackAnywhere, Cluster};

// An ordinary start without a marker: the leader opens in Mode::Leader, and its marker comes with its first write
machine TLazyNobodyPulled { start state S { entry { new Cluster(With(ListLost(WriteNobodyPulled()), MARKER_AT_FIRST_WRITE)); } } }
test tcLazyNobodyPulled [main=TLazyNobodyPulled]: {TLazyNobodyPulled, Cluster};
machine TLazyBehindTwice { start state S { entry { new Cluster(With(BehindReplaceTwice(), MARKER_AT_FIRST_WRITE)); } } }
test tcLazyBehindTwice [main=TLazyBehindTwice]: {TLazyBehindTwice, Cluster};

// Second line of defence: without the rule nothing fails within the bounds
machine TRefusedCounts { start state S { entry { new Cluster(With(Forked(), REFUSED_COUNTS)); } } }
test tcRefusedCounts [main=TRefusedCounts]: {TRefusedCounts, Cluster};
machine TOldCountKept { start state S { entry { new Cluster(With(Forked(), OLD_COUNT_KEPT)); } } }
test tcOldCountKept [main=TOldCountKept]: {TOldCountKept, Cluster};
machine TVacuumDuringCopy { start state S { entry { new Cluster(With(With(Copying(), VACUUM_DURING_COPY), OLD_COUNT_KEPT)); } } }
test tcVacuumDuringCopy [main=TVacuumDuringCopy]: {TVacuumDuringCopy, Cluster};
machine TCopyFileGone { start state S { entry { new Cluster(Deny(With(With(Copying(), VACUUM_DURING_COPY), OLD_COUNT_KEPT), "a file of the copy is gone")); } } }
test tcCopyFileGone [main=TCopyFileGone]: {TCopyFileGone, Cluster};
machine TUncountedKept { start state S { entry { new Cluster(With(DiskLost(), UNCOUNTED_KEPT)); } } }
test tcUncountedKept [main=TUncountedKept]: {TUncountedKept, Cluster};
machine TNoteOutlivesDisk { start state S { entry { new Cluster(With(DiskLost(), NOTE_OUTLIVES_DISK)); } } }
test tcNoteOutlivesDisk [main=TNoteOutlivesDisk]: {TNoteOutlivesDisk, Cluster};

// What the replacements reach
machine TOldLeaderRead { start state S { entry { new Cluster(Deny(Replacing(), "a leader that was stopped is started to be read")); } } }
test tcOldLeaderRead [main=TOldLeaderRead]: {TOldLeaderRead, Cluster};
machine TStopsAtWork { start state S { entry { new Cluster(Deny(Replacing(), "a node stops while the operator is at work")); } } }
test tcStopsAtWork [main=TStopsAtWork]: {TStopsAtWork, Cluster};
machine TPromotedTwice { start state S { entry { new Cluster(Deny(ListLost(Replacing()), "a node is promoted twice")); } } }
test tcPromotedTwice [main=TPromotedTwice]: {TPromotedTwice, Cluster};
machine TLostBeforeSaved { start state S { entry { new Cluster(Deny(DiskLost(), "a promoted node is lost before its list is saved")); } } }
test tcLostBeforeSaved [main=TLostBeforeSaved]: {TLostBeforeSaved, Cluster};
machine TTwoNotedDiffer { start state S { entry { new Cluster(Deny(PromotedInTurn(), "two nodes with a note differ")); } } }
test tcTwoNotedDiffer [main=TTwoNotedDiffer]: {TTwoNotedDiffer, Cluster};
machine TNotedLeftOut { start state S { entry { new Cluster(Deny(SameSequence(), "a node with a note is left out")); } } }
test tcNotedLeftOut [main=TNotedLeftOut]: {TNotedLeftOut, Cluster};
machine TDoesNotCount { start state S { entry { new Cluster(Deny(Replacing(), "a node does not count")); } } }
test tcDoesNotCount [main=TDoesNotCount]: {TDoesNotCount, Cluster};
machine TBelowEveryMarker { start state S { entry { new Cluster(Deny(NoMarkerYet(), "a node counts below every marker")); } } }
test tcBelowEveryMarker [main=TBelowEveryMarker]: {TBelowEveryMarker, Cluster};
machine TAbandonedLeads { start state S { entry { new Cluster(Deny(DiskLost(), "an abandoned history leads")); } } }
test tcAbandonedLeads [main=TAbandonedLeads]: {TAbandonedLeads, Cluster};
machine TAbsentComesBack { start state S { entry { new Cluster(Deny(OnlyAbandonedLeft(), "a write shown absent comes back")); } } }
test tcAbsentComesBack [main=TAbsentComesBack]: {TAbsentComesBack, Cluster};
machine TOutlivesOne { start state S { entry { new Cluster(Deny(Replacing(), "a commit outlives one replacement and not the next")); } } }
test tcOutlivesOne [main=TOutlivesOne]: {TOutlivesOne, Cluster};
machine TSliceAfterStop { start state S { entry { new Cluster(Deny(ReplacingInFlight(), "slice applied after the leader stopped")); } } }
test tcSliceAfterStop [main=TSliceAfterStop]: {TSliceAfterStop, Cluster};
machine TPlanned { start state S { entry { new Cluster(Deny(HandingOver(), "planned handover")); } } }
test tcPlanned [main=TPlanned]: {TPlanned, Cluster};
machine TForkedTold { start state S { entry { new Cluster(Deny(Replacing(), "forked node ahead told")); } } }
test tcForkedTold [main=TForkedTold]: {TForkedTold, Cluster};
machine TForkedForMarker { start state S { entry { new Cluster(Deny(Replacing(), "forked for a marker alone")); } } }
test tcForkedForMarker [main=TForkedForMarker]: {TForkedForMarker, Cluster};
machine TAtRest { start state S { entry { new Cluster(Deny(Replacing(), "all at rest after a replacement")); } } }
test tcAtRest [main=TAtRest]: {TAtRest, Cluster};

// Four nodes, exhausted from the states where a rule matters
machine TFourInTurn { start state S { entry { new Cluster(FourPromotedInTurn()); } } }
test tcFourInTurn [main=TFourInTurn]: {TFourInTurn, Cluster};
machine TFourRemoving { start state S { entry { new Cluster(OneHistory(FourRemoving())); } } }
test tcFourRemoving [main=TFourRemoving]: {TFourRemoving, Cluster};

// Four nodes, six writes, five replacements, a lost disk: sampled, not exhausted
machine TFourReference { start state S { entry { new Cluster(FourNodes()); } } }
test tcFourReference [main=TFourReference]: {TFourReference, Cluster};
machine TFourSilentIgnored { start state S { entry { new Cluster(Without(FourNodes(), SILENT_IGNORED)); } } }
test tcFourSilentIgnored [main=TFourSilentIgnored]: {TFourSilentIgnored, Cluster};
machine TFourFollowerVacuums { start state S { entry { new Cluster(Without(FourNodes(), FOLLOWER_VACUUMS_FREELY)); } } }
test tcFourFollowerVacuums [main=TFourFollowerVacuums]: {TFourFollowerVacuums, Cluster};
machine TFourServesEarly { start state S { entry { new Cluster(Without(FourNodes(), SERVES_EARLY)); } } }
test tcFourServesEarly [main=TFourServesEarly]: {TFourServesEarly, Cluster};
machine TFourAdding { start state S { entry { new Cluster(OneHistory(AddingToThree())); } } }
test tcFourAdding [main=TFourAdding]: {TFourAdding, Cluster};
machine TFourNewNodeNotCounted { start state S { entry { new Cluster(With(AddingToThree(), SILENT_IGNORED)); } } }
test tcFourNewNodeNotCounted [main=TFourNewNodeNotCounted]: {TFourNewNodeNotCounted, Cluster};
machine TFourNotedAsked { start state S { entry { new Cluster(Without(FourNodes(), NOTED_ASKED)); } } }
test tcFourNotedAsked [main=TFourNotedAsked]: {TFourNotedAsked, Cluster};

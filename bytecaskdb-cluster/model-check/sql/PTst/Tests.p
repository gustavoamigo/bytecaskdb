// SPDX-License-Identifier: MIT
// One machine and one test for each row of checks.txt, in its order. quiet() is a
// configuration in which nothing goes wrong; each test sets what may.

// What a connection must see (PSrc/Connection.p)
// The text as it is. Each row lets other things go wrong.
machine TestConnReference { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 2, 2); c.conclusive = true; c.crashes = 1; c.throws = 1; c.restarts = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnReference [main=TestConnReference]: { TestConnReference, Connection };
machine TestConnThree { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 3); c.conclusive = true; c.crashes = 1; c.restarts = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnThree [main=TestConnThree]: { TestConnThree, Connection };
machine TestConnReplaced { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 2, 2); c.conclusive = true; c.crashes = 1; c.throws = 1; c.replacements = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnReplaced [main=TestConnReplaced]: { TestConnReplaced, Connection };
machine TestConnNotCounted { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 2, 2); c.conclusive = true; c.crashes = 1; c.restarts = 1; c.replacements = 1; c.counts = false; new Connection(c); } } }
test tcConnNotCounted [main=TestConnNotCounted]: { TestConnNotCounted, Connection };
machine TestConnEmbedded { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.embedded = true; c.crashes = 1; c.restarts = 1; c.replacements = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnEmbedded [main=TestConnEmbedded]: { TestConnEmbedded, Connection };
machine TestConnEmbeddedNotCounted { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.embedded = true; c.restarts = 1; c.replacements = 1; c.counts = false; new Connection(c); } } }
test tcConnEmbeddedNotCounted [main=TestConnEmbeddedNotCounted]: { TestConnEmbeddedNotCounted, Connection };
machine TestConnUpdate { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 0); c.conclusive = true; c.updates = 2; c.crashes = 1; c.restarts = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnUpdate [main=TestConnUpdate]: { TestConnUpdate, Connection };
machine TestConnUpdateReplaced { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 0); c.conclusive = true; c.updates = 2; c.replacements = 1; c.embedded = true; new Connection(c); } } }
test tcConnUpdateReplaced [main=TestConnUpdateReplaced]: { TestConnUpdateReplaced, Connection };
machine TestConnLock { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 1); c.conclusive = true; c.locks = 1; c.crashes = 1; c.embedded = true; new Connection(c); } } }
test tcConnLock [main=TestConnLock]: { TestConnLock, Connection };
machine TestConnLockReplaced { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 0); c.conclusive = true; c.locks = 1; c.updates = 1; c.replacements = 1; c.embedded = true; new Connection(c); } } }
test tcConnLockReplaced [main=TestConnLockReplaced]: { TestConnLockReplaced, Connection };
machine TestConnLeads { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 2, 2); c.conclusive = true; c.throws = 1; c.restarts = 1; c.replacements = 1; c.leads = true; new Connection(c); } } }
test tcConnLeads [main=TestConnLeads]: { TestConnLeads, Connection };

// A node that is further behind than the limit (PSrc/Connection.p)
// The text as it is, then one rule removed.
machine TestConnFarBehind { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.waits = 2; c.others = 1; c.crashes = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnFarBehind [main=TestConnFarBehind]: { TestConnFarBehind, Connection };
machine TestConnFarBehindStart { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.waits = 2; c.others = 1; c.restarts = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnFarBehindStart [main=TestConnFarBehindStart]: { TestConnFarBehindStart, Connection };
machine TestConnRunsOn { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.embedded = true; c.waits = 2; c.replacements = 1; c.runsOn = true; c.otherWaits = true; new Connection(c); } } }
test tcConnRunsOn [main=TestConnRunsOn]: { TestConnRunsOn, Connection };

// A client that has lost its connection (PSrc/Connection.p)
// The text as it is. The connection breaks at any moment of the INSERT, which may be refused
// as TooOld and run again. The client opens a new connection at any time after.
machine TestConnBackRestart { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 3); c.conclusive = true; c.breaks = 1; c.breaksEarly = true; c.tooOld = 1; c.crashes = 1; c.restarts = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnBackRestart [main=TestConnBackRestart]: { TestConnBackRestart, Connection };
machine TestConnBackThrow { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 3); c.conclusive = true; c.breaks = 1; c.breaksEarly = true; c.tooOld = 1; c.throws = 1; c.restarts = 1; new Connection(c); } } }
test tcConnBackThrow [main=TestConnBackThrow]: { TestConnBackThrow, Connection };
machine TestConnBackReplaced { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 3); c.conclusive = true; c.breaks = 1; c.breaksEarly = true; c.tooOld = 1; c.replacements = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnBackReplaced [main=TestConnBackReplaced]: { TestConnBackReplaced, Connection };
machine TestConnBackLeads { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 3); c.conclusive = true; c.breaks = 1; c.breaksEarly = true; c.tooOld = 1; c.leads = true; c.throws = 1; c.restarts = 1; c.replacements = 1; new Connection(c); } } }
test tcConnBackLeads [main=TestConnBackLeads]: { TestConnBackLeads, Connection };
machine TestConnBackOther { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.breaks = 1; c.breaksEarly = true; c.tooOld = 1; c.others = 1; c.crashes = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnBackOther [main=TestConnBackOther]: { TestConnBackOther, Connection };
machine TestConnBackOtherTwice { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.breaks = 1; c.breaksEarly = true; c.others = 2; new Connection(c); } } }
test tcConnBackOtherTwice [main=TestConnBackOtherTwice]: { TestConnBackOtherTwice, Connection };
machine TestConnBackNotCounted { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.breaks = 1; c.breaksEarly = true; c.tooOld = 1; c.others = 1; c.replacements = 1; c.counts = false; new Connection(c); } } }
test tcConnBackNotCounted [main=TestConnBackNotCounted]: { TestConnBackNotCounted, Connection };
machine TestConnBackPool { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 2, 2); c.conclusive = true; c.breaks = 1; c.breaksEarly = true; c.tooOld = 1; c.breaksOne = true; c.others = 1; new Connection(c); } } }
test tcConnBackPool [main=TestConnBackPool]: { TestConnBackPool, Connection };
machine TestConnBackLock { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 1); c.conclusive = true; c.breaks = 1; c.locks = 1; c.crashes = 1; new Connection(c); } } }
test tcConnBackLock [main=TestConnBackLock]: { TestConnBackLock, Connection };
machine TestConnBackTwice { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 3); c.conclusive = true; c.breaks = 2; c.breaksEarly = true; c.tooOld = 1; c.crashes = 1; new Connection(c); } } }
test tcConnBackTwice [main=TestConnBackTwice]: { TestConnBackTwice, Connection };

// The two together, larger (PSrc/Connection.p): sampled
machine TestConnSampledServer { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 3, 4); c.conclusive = true; c.updates = 2; c.locks = 1; c.crashes = 2; c.throws = 2; c.restarts = 2; c.replacements = 1; c.otherWaits = true; c.waits = 3; new Connection(c); } } }
test tcConnSampledServer [main=TestConnSampledServer]: { TestConnSampledServer, Connection };
machine TestConnSampledEmbedded { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 2, 4); c.conclusive = true; c.embedded = true; c.updates = 2; c.locks = 1; c.crashes = 2; c.throws = 2; c.restarts = 2; c.replacements = 1; c.otherWaits = true; c.waits = 3; new Connection(c); } } }
test tcConnSampledEmbedded [main=TestConnSampledEmbedded]: { TestConnSampledEmbedded, Connection };
machine TestConnSampledBack { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 2, 5); c.conclusive = true; c.updates = 1; c.locks = 1; c.crashes = 2; c.throws = 2; c.restarts = 2; c.replacements = 1; c.tooOld = 2; c.others = 2; c.breaks = 2; c.breaksOne = true; c.breaksEarly = true; c.otherWaits = true; c.waits = 3; new Connection(c); } } }
test tcConnSampledBack [main=TestConnSampledBack]: { TestConnSampledBack, Connection };

// Situations that the rows above reach (PSrc/Connection.p)
machine TestConnReach1 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R1 08007 for a write that is in the log", 1, 2); new Connection(c); } } }
test tcConnReach1 [main=TestConnReach1]: { TestConnReach1, Connection };
machine TestConnReach2 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R2 08007 while the request is still on its way", 1, 2); new Connection(c); } } }
test tcConnReach2 [main=TestConnReach2]: { TestConnReach2, Connection };
machine TestConnReach3 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R3 an INSERT after the first one wrote the row", 1, 2); c.crashes = 1; new Connection(c); } } }
test tcConnReach3 [main=TestConnReach3]: { TestConnReach3, Connection };
machine TestConnReach4 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R4 a statement waited for its connection's commit", 1, 2); new Connection(c); } } }
test tcConnReach4 [main=TestConnReach4]: { TestConnReach4, Connection };
machine TestConnReach5 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R5 a call was refused because its catch_up() failed", 1, 2); new Connection(c); } } }
test tcConnReach5 [main=TestConnReach5]: { TestConnReach5, Connection };
machine TestConnReach6 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R6 a call was refused because its own commit had not come and no leader could send it", 1, 2); c.crashes = 1; new Connection(c); } } }
test tcConnReach6 [main=TestConnReach6]: { TestConnReach6, Connection };
machine TestConnReach7 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R7 a refusal was reported before the node held what caused it", 1, 0); c.updates = 1; new Connection(c); } } }
test tcConnReach7 [main=TestConnReach7]: { TestConnReach7, Connection };
machine TestConnReach8 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R8 the node stopped with a commit on its way", 1, 2); c.restarts = 1; new Connection(c); } } }
test tcConnReach8 [main=TestConnReach8]: { TestConnReach8, Connection };
machine TestConnReach9 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R9 a client was told that its commit is lost", 1, 2); c.embedded = true; c.replacements = 1; new Connection(c); } } }
test tcConnReach9 [main=TestConnReach9]: { TestConnReach9, Connection };
machine TestConnReach11 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R11 a commit returned success after its connection was gone", 1, 2); c.breaks = 1; new Connection(c); } } }
test tcConnReach11 [main=TestConnReach11]: { TestConnReach11, Connection };
machine TestConnReach12 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R12 a client came back after the statement it did not hear of had ended", 1, 2); c.breaks = 1; new Connection(c); } } }
test tcConnReach12 [main=TestConnReach12]: { TestConnReach12, Connection };
machine TestConnReach14 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R14 a connection was refused a read for another's 08007", 2, 2); new Connection(c); } } }
test tcConnReach14 [main=TestConnReach14]: { TestConnReach14, Connection };
machine TestConnReach15 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R15 the position of a refusal was dropped after a replacement", 1, 0); c.updates = 2; c.embedded = true; c.replacements = 1; new Connection(c); } } }
test tcConnReach15 [main=TestConnReach15]: { TestConnReach15, Connection };
machine TestConnReach16 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R16 a commit that wrote nothing returned with here = false", 1, 0); c.locks = 1; new Connection(c); } } }
test tcConnReach16 [main=TestConnReach16]: { TestConnReach16, Connection };
machine TestConnReach17 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R17 08007 for a write of the leader itself that threw", 1, 2); c.leads = true; c.throws = 1; new Connection(c); } } }
test tcConnReach17 [main=TestConnReach17]: { TestConnReach17, Connection };
machine TestConnReach18 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R18 a write that threw came back", 1, 2); c.throws = 1; new Connection(c); } } }
test tcConnReach18 [main=TestConnReach18]: { TestConnReach18, Connection };
machine TestConnReach20 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R20 a call was refused because what refused its commit had not come and no leader could send it", 1, 0); c.updates = 2; c.crashes = 1; new Connection(c); } } }
test tcConnReach20 [main=TestConnReach20]: { TestConnReach20, Connection };
machine TestConnReach23 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R23 the statement of a connection that is gone runs its INSERT again", 1, 2); c.breaks = 1; c.tooOld = 1; new Connection(c); } } }
test tcConnReach23 [main=TestConnReach23]: { TestConnReach23, Connection };
machine TestConnReach26 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R26 a new connection was refused a read while a commit of another runs", 1, 2); c.breaks = 1; c.others = 1; new Connection(c); } } }
test tcConnReach26 [main=TestConnReach26]: { TestConnReach26, Connection };
machine TestConnReach28 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R28 a call was served once the node had reached the position it had kept", 1, 2); new Connection(c); } } }
test tcConnReach28 [main=TestConnReach28]: { TestConnReach28, Connection };
machine TestConnReach29 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R29 a commit returned Unknown after the leader was asked, and the position kept is dropped", 1, 2); c.others = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnReach29 [main=TestConnReach29]: { TestConnReach29, Connection };
machine TestConnReach30 { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R30 the leader was replaced, and the node asks again", 1, 2); c.embedded = true; c.replacements = 1; c.runsOn = true; new Connection(c); } } }
test tcConnReach30 [main=TestConnReach30]: { TestConnReach30, Connection };

// What the text says it does not give (PSrc/Connection.p)
machine TestConnLimitNotReached { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.trusts = true; c.breaks = 1; c.breaksEarly = true; new Connection(c); } } }
test tcConnLimitNotReached [main=TestConnLimitNotReached]: { TestConnLimitNotReached, Connection };
machine TestConnLimitNotShown { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R25 a statement that had not reached its commit when its connection broke commits before the read, and is not shown", 1, 2); c.breaks = 1; c.breaksEarly = true; new Connection(c); } } }
test tcConnLimitNotShown [main=TestConnLimitNotShown]: { TestConnLimitNotShown, Connection };
machine TestConnLimitOpenConnection { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 2, 2); c.trusts = true; c.breaks = 1; c.breaksOne = true; new Connection(c); } } }
test tcConnLimitOpenConnection [main=TestConnLimitOpenConnection]: { TestConnLimitOpenConnection, Connection };
machine TestConnLimitNewRefused { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R19 a new connection was refused a read for another's commit that had returned", 1, 2); c.breaks = 1; c.others = 1; c.crashes = 1; new Connection(c); } } }
test tcConnLimitNewRefused [main=TestConnLimitNewRefused]: { TestConnLimitNewRefused, Connection };
machine TestConnLimitNotCounted { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R13 a commit that returned with here = true is gone, and its caller is not told", 1, 2); c.embedded = true; c.replacements = 1; c.counts = false; new Connection(c); } } }
test tcConnLimitNotCounted [main=TestConnLimitNotCounted]: { TestConnLimitNotCounted, Connection };
machine TestConnLimitWaitedFor { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R24 a commit whose position was waited for is gone, and its caller is not told", 1, 1); c.embedded = true; c.updates = 1; c.replacements = 1; c.counts = false; new Connection(c); } } }
test tcConnLimitWaitedFor [main=TestConnLimitWaitedFor]: { TestConnLimitWaitedFor, Connection };
machine TestConnLimitLeader { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R13 a commit that returned with here = true is gone, and its caller is not told", 1, 2); c.embedded = true; c.leads = true; c.replacements = 1; new Connection(c); } } }
test tcConnLimitLeader [main=TestConnLimitLeader]: { TestConnLimitLeader, Connection };
machine TestConnLimitUntold { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R10 a row whose INSERT returned success is gone, and nothing told its client", 1, 2); c.replacements = 1; new Connection(c); } } }
test tcConnLimitUntold [main=TestConnLimitUntold]: { TestConnLimitUntold, Connection };
machine TestConnLimitHeldBack { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R27 a new connection was refused a read while a refused statement is run again, with a healthy leader", 1, 1); c.breaks = 1; c.tooOld = 1; new Connection(c); } } }
test tcConnLimitHeldBack [main=TestConnLimitHeldBack]: { TestConnLimitHeldBack, Connection };
machine TestConnLimitReconnects { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "R31 a client that opens a connection for each call is refused again, for a later commit, though the node has reached the first", 2, 1); c.updates = 1; c.others = 2; c.otherOrphan = true; c.waits = 2; c.reconnects = 1; new Connection(c); } } }
test tcConnLimitReconnects [main=TestConnLimitReconnects]: { TestConnLimitReconnects, Connection };

// After an Unknown and after a start: one rule removed (PSrc/Connection.p)
machine TestConnNodeForgets { start state S { entry { var c: tConnConfig; c = quiet(ConnNodeForgets, "", 1, 2); c.restarts = 1; new Connection(c); } } }
test tcConnNodeForgets [main=TestConnNodeForgets]: { TestConnNodeForgets, Connection };
machine TestConnNothingAfterUnknown { start state S { entry { var c: tConnConfig; c = quiet(ConnNothingAfterUnknown, "", 1, 2); new Connection(c); } } }
test tcConnNothingAfterUnknown [main=TestConnNothingAfterUnknown]: { TestConnNothingAfterUnknown, Connection };
machine TestConnOnlyItsOwn { start state S { entry { var c: tConnConfig; c = quiet(ConnOnlyItsOwn, "", 2, 2); new Connection(c); } } }
test tcConnOnlyItsOwn [main=TestConnOnlyItsOwn]: { TestConnOnlyItsOwn, Connection };
machine TestConnGoneUnknown { start state S { entry { var c: tConnConfig; c = quiet(ConnGoneUnknown, "", 1, 2); c.breaks = 1; new Connection(c); } } }
test tcConnGoneUnknown [main=TestConnGoneUnknown]: { TestConnGoneUnknown, Connection };
machine TestConnLeaderReadsOn { start state S { entry { var c: tConnConfig; c = quiet(ConnLeaderReadsOn, "", 1, 2); c.throws = 1; c.leads = true; new Connection(c); } } }
test tcConnLeaderReadsOn [main=TestConnLeaderReadsOn]: { TestConnLeaderReadsOn, Connection };
machine TestConnJoinsCatchUp { start state S { entry { var c: tConnConfig; c = quiet(ConnJoinsCatchUp, "", 1, 2); new Connection(c); } } }
test tcConnJoinsCatchUp [main=TestConnJoinsCatchUp]: { TestConnJoinsCatchUp, Connection };
machine TestConnRunsAfterFailedCatchUp { start state S { entry { var c: tConnConfig; c = quiet(ConnRunsAfterFailedCatchUp, "", 1, 2); new Connection(c); } } }
test tcConnRunsAfterFailedCatchUp [main=TestConnRunsAfterFailedCatchUp]: { TestConnRunsAfterFailedCatchUp, Connection };
machine TestConnAsksAgain { start state S { entry { var c: tConnConfig; c = quiet(ConnAsksAgain, "", 1, 2); c.waits = 2; c.others = 1; new Connection(c); } } }
test tcConnAsksAgain [main=TestConnAsksAgain]: { TestConnAsksAgain, Connection };
machine TestConnCancelDropsAsked { start state S { entry { var c: tConnConfig; c = quiet(ConnCancelDropsAsked, "", 1, 2); c.cancels = true; c.noLimit = true; c.others = 1; new Connection(c); } } }
test tcConnCancelDropsAsked [main=TestConnCancelDropsAsked]: { TestConnCancelDropsAsked, Connection };
machine TestConnCancelKeepsAsked { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.cancels = true; c.noLimit = true; c.others = 1; new Connection(c); } } }
test tcConnCancelKeepsAsked [main=TestConnCancelKeepsAsked]: { TestConnCancelKeepsAsked, Connection };
machine TestConnKeptForLaterUnknown { start state S { entry { var c: tConnConfig; c = quiet(ConnKeptForLaterUnknown, "", 1, 2); c.others = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnKeptForLaterUnknown [main=TestConnKeptForLaterUnknown]: { TestConnKeptForLaterUnknown, Connection };
machine TestConnAskedOutlives { start state S { entry { var c: tConnConfig; c = quiet(ConnAskedOutlives, "", 1, 2); c.others = 1; c.restarts = 1; c.otherWaits = true; new Connection(c); } } }
test tcConnAskedOutlives [main=TestConnAskedOutlives]: { TestConnAskedOutlives, Connection };
machine TestConnAskedOtherIsLimit { start state S { entry { var c: tConnConfig; c = quiet(ConnAskedOtherIsLimit, "", 1, 2); c.embedded = true; c.waits = 2; c.replacements = 1; c.runsOn = true; new Connection(c); } } }
test tcConnAskedOtherIsLimit [main=TestConnAskedOtherIsLimit]: { TestConnAskedOtherIsLimit, Connection };
machine TestConnRetriesUnknown { start state S { entry { var c: tConnConfig; c = quiet(ConnRetriesUnknown, "", 1, 2); new Connection(c); } } }
test tcConnRetriesUnknown [main=TestConnRetriesUnknown]: { TestConnRetriesUnknown, Connection };
machine TestConnParseDoesNotWait { start state S { entry { var c: tConnConfig; c = quiet(ConnParseDoesNotWait, "", 1, 2); new Connection(c); } } }
test tcConnParseDoesNotWait [main=TestConnParseDoesNotWait]: { TestConnParseDoesNotWait, Connection };
machine TestConnCatchUpSettlesNothing { start state S { entry { var c: tConnConfig; c = quiet(ConnCatchUpSettlesNothing, "", 1, 2); new Connection(c); } } }
test tcConnCatchUpSettlesNothing [main=TestConnCatchUpSettlesNothing]: { TestConnCatchUpSettlesNothing, Connection };
machine TestConnCatchUpDoesNotWait { start state S { entry { var c: tConnConfig; c = quiet(ConnCatchUpDoesNotWait, "", 1, 2); new Connection(c); } } }
test tcConnCatchUpDoesNotWait [main=TestConnCatchUpDoesNotWait]: { TestConnCatchUpDoesNotWait, Connection };
machine TestConnAsksDegraded { start state S { entry { var c: tConnConfig; c = quiet(ConnAsksDegraded, "", 1, 2); c.throws = 1; new Connection(c); } } }
test tcConnAsksDegraded [main=TestConnAsksDegraded]: { TestConnAsksDegraded, Connection };

// The position of a connection: one rule removed (PSrc/Connection.p)
machine TestConnForgetsNotHere { start state S { entry { var c: tConnConfig; c = quiet(ConnForgetsNotHere, "", 1, 2); new Connection(c); } } }
test tcConnForgetsNotHere [main=TestConnForgetsNotHere]: { TestConnForgetsNotHere, Connection };
machine TestConnRefusalLeavesNothing { start state S { entry { var c: tConnConfig; c = quiet(ConnRefusalLeavesNothing, "", 1, 0); c.updates = 2; new Connection(c); } } }
test tcConnRefusalLeavesNothing [main=TestConnRefusalLeavesNothing]: { TestConnRefusalLeavesNothing, Connection };
machine TestConnNotHereIsError { start state S { entry { var c: tConnConfig; c = quiet(ConnNotHereIsError, "", 1, 2); new Connection(c); } } }
test tcConnNotHereIsError [main=TestConnNotHereIsError]: { TestConnNotHereIsError, Connection };
machine TestConnLockLeaves { start state S { entry { var c: tConnConfig; c = quiet(ConnLockLeaves, "", 1, 1); c.locks = 1; c.crashes = 1; new Connection(c); } } }
test tcConnLockLeaves [main=TestConnLockLeaves]: { TestConnLockLeaves, Connection };
machine TestConnLockLeavesLost { start state S { entry { var c: tConnConfig; c = quiet(ConnLockLeaves, "", 1, 1); c.locks = 1; c.replacements = 1; c.embedded = true; new Connection(c); } } }
test tcConnLockLeavesLost [main=TestConnLockLeavesLost]: { TestConnLockLeavesLost, Connection };
machine TestConnCatchUpForPosition { start state S { entry { var c: tConnConfig; c = quiet(ConnCatchUpForPosition, "", 1, 2); c.replacements = 1; c.embedded = true; new Connection(c); } } }
test tcConnCatchUpForPosition [main=TestConnCatchUpForPosition]: { TestConnCatchUpForPosition, Connection };
machine TestConnLostIsReached { start state S { entry { var c: tConnConfig; c = quiet(ConnLostIsReached, "", 1, 2); c.replacements = 1; c.embedded = true; new Connection(c); } } }
test tcConnLostIsReached [main=TestConnLostIsReached]: { TestConnLostIsReached, Connection };
machine TestConnLostIsNoLeader { start state S { entry { var c: tConnConfig; c = quiet(ConnLostIsNoLeader, "", 1, 2); c.updates = 1; c.replacements = 1; c.embedded = true; new Connection(c); } } }
test tcConnLostIsNoLeader [main=TestConnLostIsNoLeader]: { TestConnLostIsNoLeader, Connection };
machine TestConnRefusalSaidLost { start state S { entry { var c: tConnConfig; c = quiet(ConnRefusalSaidLost, "", 1, 0); c.updates = 2; c.replacements = 1; c.embedded = true; new Connection(c); } } }
test tcConnRefusalSaidLost [main=TestConnRefusalSaidLost]: { TestConnRefusalSaidLost, Connection };
machine TestConnWaitIgnoresMarker { start state S { entry { var c: tConnConfig; c = quiet(ConnWaitIgnoresMarker, "", 1, 1); c.updates = 1; c.replacements = 1; c.embedded = true; new Connection(c); } } }
test tcConnWaitIgnoresMarker [main=TestConnWaitIgnoresMarker]: { TestConnWaitIgnoresMarker, Connection };

// What a new connection waits for: one rule removed (PSrc/Connection.p)
// In each the connection breaks during an INSERT, and the client reads on a new one.
machine TestConnNewDoesNotWait { start state S { entry { var c: tConnConfig; c = quiet(ConnNewDoesNotWait, "", 1, 2); c.breaks = 1; new Connection(c); } } }
test tcConnNewDoesNotWait [main=TestConnNewDoesNotWait]: { TestConnNewDoesNotWait, Connection };
machine TestConnNewNotForRetry { start state S { entry { var c: tConnConfig; c = quiet(ConnNewNotForRetry, "", 1, 3); c.tooOld = 1; c.breaks = 1; new Connection(c); } } }
test tcConnNewNotForRetry [main=TestConnNewNotForRetry]: { TestConnNewNotForRetry, Connection };
machine TestConnNewAsksBetween { start state S { entry { var c: tConnConfig; c = quiet(ConnNewAsksBetween, "", 1, 3); c.tooOld = 1; c.breaks = 1; new Connection(c); } } }
test tcConnNewAsksBetween [main=TestConnNewAsksBetween]: { TestConnNewAsksBetween, Connection };
machine TestConnNewPositionFirst { start state S { entry { var c: tConnConfig; c = quiet(ConnNewPositionFirst, "", 1, 2); c.breaks = 1; new Connection(c); } } }
test tcConnNewPositionFirst [main=TestConnNewPositionFirst]: { TestConnNewPositionFirst, Connection };
machine TestConnNewWaitsForHealthy { start state S { entry { var c: tConnConfig; c = quiet(ConnNewWaitsForHealthy, "", 1, 2); c.others = 1; c.breaks = 1; new Connection(c); } } }
test tcConnNewWaitsForHealthy [main=TestConnNewWaitsForHealthy]: { TestConnNewWaitsForHealthy, Connection };
machine TestConnNewWaitsForLater { start state S { entry { var c: tConnConfig; c = quiet(ConnNewWaitsForLater, "", 1, 2); c.others = 1; c.breaks = 1; new Connection(c); } } }
test tcConnNewWaitsForLater [main=TestConnNewWaitsForLater]: { TestConnNewWaitsForLater, Connection };
machine TestConnNewFollowsKept { start state S { entry { var c: tConnConfig; c = quiet(ConnNewFollowsKept, "", 1, 2); c.others = 1; c.otherOrphan = true; c.breaks = 2; new Connection(c); } } }
test tcConnNewFollowsKept [main=TestConnNewFollowsKept]: { TestConnNewFollowsKept, Connection };
machine TestConnKeepsNothing { start state S { entry { var c: tConnConfig; c = quiet(ConnKeepsNothing, "", 1, 2); c.breaks = 1; new Connection(c); } } }
test tcConnKeepsNothing [main=TestConnKeepsNothing]: { TestConnKeepsNothing, Connection };
machine TestConnKeepsNotTheGone { start state S { entry { var c: tConnConfig; c = quiet(ConnKeepsNotTheGone, "", 1, 2); c.breaks = 1; new Connection(c); } } }
test tcConnKeepsNotTheGone [main=TestConnKeepsNotTheGone]: { TestConnKeepsNotTheGone, Connection };
machine TestConnKeepsLock { start state S { entry { var c: tConnConfig; c = quiet(ConnKeepsLock, "", 1, 2); c.locks = 1; c.crashes = 1; c.breaks = 1; new Connection(c); } } }
test tcConnKeepsLock [main=TestConnKeepsLock]: { TestConnKeepsLock, Connection };
machine TestConnKeptOutlives { start state S { entry { var c: tConnConfig; c = quiet(ConnKeptOutlives, "", 1, 2); c.others = 1; c.otherOrphan = true; c.replacements = 1; new Connection(c); } } }
test tcConnKeptOutlives [main=TestConnKeptOutlives]: { TestConnKeptOutlives, Connection };

// That every call returns (PSrc/Connection.p)
// The leader dies, or its disk write fails, and it stays like that. In the text as it is
// every wait may run out; without a limit, a cancel request, close() or a stop ends it.
machine TestConnEndsLeaderAway { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.crashes = 1; c.away = true; c.calls = 3; c.breaks = 1; c.breaksEarly = true; c.tooOld = 1; new Connection(c); } } }
test tcConnEndsLeaderAway [main=TestConnEndsLeaderAway]: { TestConnEndsLeaderAway, Connection };
machine TestConnEndsPool { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 2, 1); c.conclusive = true; c.breaks = 1; c.breaksOne = true; c.crashes = 1; c.others = 1; c.away = true; c.calls = 3; new Connection(c); } } }
test tcConnEndsPool [main=TestConnEndsPool]: { TestConnEndsPool, Connection };
machine TestConnEndsDegraded { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.throws = 1; c.leads = true; c.away = true; c.calls = 3; c.breaks = 1; c.breaksEarly = true; c.tooOld = 1; new Connection(c); } } }
test tcConnEndsDegraded [main=TestConnEndsDegraded]: { TestConnEndsDegraded, Connection };
machine TestConnEndsUpdate { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 1); c.conclusive = true; c.updates = 2; c.crashes = 1; c.away = true; c.calls = 3; new Connection(c); } } }
test tcConnEndsUpdate [main=TestConnEndsUpdate]: { TestConnEndsUpdate, Connection };
machine TestConnEndsByCancel { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.cancels = true; c.others = 1; c.crashes = 1; c.away = true; c.calls = 3; c.noLimit = true; new Connection(c); } } }
test tcConnEndsByCancel [main=TestConnEndsByCancel]: { TestConnEndsByCancel, Connection };
machine TestConnEndsByClose { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.embedded = true; c.closes = true; c.others = 1; c.crashes = 1; c.away = true; c.calls = 3; c.noLimit = true; new Connection(c); } } }
test tcConnEndsByClose [main=TestConnEndsByClose]: { TestConnEndsByClose, Connection };
machine TestConnEndsByStop { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.conclusive = true; c.closes = true; c.breaks = 1; c.breaksEarly = true; c.tooOld = 1; c.crashes = 1; c.away = true; c.calls = 3; c.noLimit = true; new Connection(c); } } }
test tcConnEndsByStop [main=TestConnEndsByStop]: { TestConnEndsByStop, Connection };
machine TestConnNoLimit { start state S { entry { var c: tConnConfig; c = quiet(ConnAsWritten, "", 1, 2); c.crashes = 1; c.noLimit = true; c.away = true; c.calls = 3; new Connection(c); } } }
test tcConnNoLimit [main=TestConnNoLimit]: { TestConnNoLimit, Connection };
machine TestConnCancelDoesNotEndWaits { start state S { entry { var c: tConnConfig; c = quiet(ConnCancelDoesNotEndWaits, "", 1, 2); c.cancels = true; c.crashes = 1; c.away = true; c.calls = 3; c.noLimit = true; new Connection(c); } } }
test tcConnCancelDoesNotEndWaits [main=TestConnCancelDoesNotEndWaits]: { TestConnCancelDoesNotEndWaits, Connection };
machine TestConnCloseDoesNotEndWaits { start state S { entry { var c: tConnConfig; c = quiet(ConnCloseDoesNotEndWaits, "", 1, 2); c.embedded = true; c.closes = true; c.crashes = 1; c.away = true; c.calls = 3; c.noLimit = true; new Connection(c); } } }
test tcConnCloseDoesNotEndWaits [main=TestConnCloseDoesNotEndWaits]: { TestConnCloseDoesNotEndWaits, Connection };
machine TestConnStopDoesNotEndWaits { start state S { entry { var c: tConnConfig; c = quiet(ConnOnlyCloseEndsWaits, "", 1, 2); c.closes = true; c.crashes = 1; c.away = true; c.calls = 3; c.noLimit = true; new Connection(c); } } }
test tcConnStopDoesNotEndWaits [main=TestConnStopDoesNotEndWaits]: { TestConnStopDoesNotEndWaits, Connection };

// The published catalog (PSrc/Catalog.p)
// The text as it is.
machine TestCatReference { start state S { entry { new Catalog((rule = CatAsWritten, deny = "", statements = 2, ddls = 1, others = 1, alone = false)); } } }
test tcCatReference [main=TestCatReference]: { TestCatReference, Catalog };
machine TestCatTwoOthers { start state S { entry { new Catalog((rule = CatAsWritten, deny = "", statements = 1, ddls = 1, others = 2, alone = false)); } } }
test tcCatTwoOthers [main=TestCatTwoOthers]: { TestCatTwoOthers, Catalog };
machine TestCatTwoDdls { start state S { entry { new Catalog((rule = CatAsWritten, deny = "", statements = 1, ddls = 2, others = 0, alone = false)); } } }
test tcCatTwoDdls [main=TestCatTwoDdls]: { TestCatTwoDdls, Catalog };
machine TestCatAlone { start state S { entry { new Catalog((rule = CatAsWritten, deny = "", statements = 1, ddls = 1, others = 2, alone = true)); } } }
test tcCatAlone [main=TestCatAlone]: { TestCatAlone, Catalog };
machine TestCatAloneLarger { start state S { entry { new Catalog((rule = CatAsWritten, deny = "", statements = 2, ddls = 2, others = 2, alone = true)); } } }
test tcCatAloneLarger [main=TestCatAloneLarger]: { TestCatAloneLarger, Catalog };
machine TestCatLarger { start state S { entry { new Catalog((rule = CatAsWritten, deny = "", statements = 3, ddls = 2, others = 3, alone = false)); } } }
test tcCatLarger [main=TestCatLarger]: { TestCatLarger, Catalog };
machine TestCatReach1 { start state S { entry { new Catalog((rule = CatAsWritten, deny = "R1 a statement met a newer engine state while a DDL of its node had no reply", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatReach1 [main=TestCatReach1]: { TestCatReach1, Catalog };
machine TestCatReach2 { start state S { entry { new Catalog((rule = CatAsWritten, deny = "R2 a pin lost the publication and kept an object of its own", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatReach2 [main=TestCatReach2]: { TestCatReach2, Catalog };
machine TestCatReach3 { start state S { entry { new Catalog((rule = CatAsWritten, deny = "R3 a DDL returned before its node had reached it", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatReach3 [main=TestCatReach3]: { TestCatReach3, Catalog };
machine TestCatReach4 { start state S { entry { new Catalog((rule = CatAsWritten, deny = "R4 the outcome of a committed DDL was Unknown", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatReach4 [main=TestCatReach4]: { TestCatReach4, Catalog };
machine TestCatReach5 { start state S { entry { new Catalog((rule = CatAsWritten, deny = "R5 a pin published a DDL's version before its commit did", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatReach5 [main=TestCatReach5]: { TestCatReach5, Catalog };
machine TestCatReach6 { start state S { entry { new Catalog((rule = CatAsWritten, deny = "R6 a DDL arrived between a statement's binding and its snapshot", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatReach6 [main=TestCatReach6]: { TestCatReach6, Catalog };
machine TestCatReach7 { start state S { entry { new Catalog((rule = CatAsWritten, deny = "R7 a DDL was refused because another of its node was in progress", statements = 1, ddls = 2, others = 1, alone = false)); } } }
test tcCatReach7 [main=TestCatReach7]: { TestCatReach7, Catalog };

// What the SQL layer does today, without a cluster (PSrc/Catalog.p)
machine TestCatPinWaits { start state S { entry { new Catalog((rule = CatPinWaits, deny = "", statements = 1, ddls = 1, others = 1, alone = true)); } } }
test tcCatPinWaits [main=TestCatPinWaits]: { TestCatPinWaits, Catalog };
machine TestCatBindPublished { start state S { entry { new Catalog((rule = CatBindPublished, deny = "", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatBindPublished [main=TestCatBindPublished]: { TestCatBindPublished, Catalog };
machine TestCatCompareObjects { start state S { entry { new Catalog((rule = CatCompareObjects, deny = "", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatCompareObjects [main=TestCatCompareObjects]: { TestCatCompareObjects, Catalog };

// The published catalog: one rule removed (PSrc/Catalog.p)
machine TestCatCheckThenStore { start state S { entry { new Catalog((rule = CatCheckThenStore, deny = "", statements = 2, ddls = 1, others = 1, alone = false)); } } }
test tcCatCheckThenStore [main=TestCatCheckThenStore]: { TestCatCheckThenStore, Catalog };
machine TestCatPublishNotHere { start state S { entry { new Catalog((rule = CatPublishNotHere, deny = "", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatPublishNotHere [main=TestCatPublishNotHere]: { TestCatPublishNotHere, Catalog };
machine TestCatPublishUnknown { start state S { entry { new Catalog((rule = CatPublishUnknown, deny = "", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatPublishUnknown [main=TestCatPublishUnknown]: { TestCatPublishUnknown, Catalog };
machine TestCatPinStoresAny { start state S { entry { new Catalog((rule = CatPinStoresAny, deny = "", statements = 2, ddls = 1, others = 1, alone = false)); } } }
test tcCatPinStoresAny [main=TestCatPinStoresAny]: { TestCatPinStoresAny, Catalog };
machine TestCatCommitStoresAny { start state S { entry { new Catalog((rule = CatCommitStoresAny, deny = "", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatCommitStoresAny [main=TestCatCommitStoresAny]: { TestCatCommitStoresAny, Catalog };
machine TestCatPinKeepsPublished { start state S { entry { new Catalog((rule = CatPinKeepsPublished, deny = "", statements = 1, ddls = 1, others = 2, alone = false)); } } }
test tcCatPinKeepsPublished [main=TestCatPinKeepsPublished]: { TestCatPinKeepsPublished, Catalog };
machine TestCatPinTrustsPublished { start state S { entry { new Catalog((rule = CatPinTrustsPublished, deny = "", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatPinTrustsPublished [main=TestCatPinTrustsPublished]: { TestCatPinTrustsPublished, Catalog };
machine TestCatRunsOldPlan { start state S { entry { new Catalog((rule = CatRunsOldPlan, deny = "", statements = 1, ddls = 1, others = 1, alone = false)); } } }
test tcCatRunsOldPlan [main=TestCatRunsOldPlan]: { TestCatRunsOldPlan, Catalog };

// Hidden row ids (PSrc/RowIds.p)
// The text as it is.
machine TestIdReference { start state S { entry { new RowIds((rule = IdAsWritten, deny = "", nodes = 1, before = 0, last = 9, inserts = 3, deletes = 2, kills = 1, leaderRestarts = 1, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdReference [main=TestIdReference]: { TestIdReference, RowIds };
machine TestIdTwoNodes { start state S { entry { new RowIds((rule = IdAsWritten, deny = "", nodes = 2, before = 0, last = 9, inserts = 2, deletes = 1, kills = 1, leaderRestarts = 1, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdTwoNodes [main=TestIdTwoNodes]: { TestIdTwoNodes, RowIds };
machine TestIdTwoDeleted { start state S { entry { new RowIds((rule = IdAsWritten, deny = "", nodes = 1, before = 2, last = 9, inserts = 2, deletes = 2, kills = 0, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdTwoDeleted [main=TestIdTwoDeleted]: { TestIdTwoDeleted, RowIds };
machine TestIdReplaced { start state S { entry { new RowIds((rule = IdAsWritten, deny = "", nodes = 1, before = 2, last = 5, inserts = 3, deletes = 1, kills = 1, leaderRestarts = 0, replacements = 1, numbers = IdNumberEach)); } } }
test tcIdReplaced [main=TestIdReplaced]: { TestIdReplaced, RowIds };
machine TestIdReplacedTwoNodes { start state S { entry { new RowIds((rule = IdAsWritten, deny = "", nodes = 2, before = 2, last = 5, inserts = 2, deletes = 1, kills = 0, leaderRestarts = 0, replacements = 1, numbers = IdNumberEach)); } } }
test tcIdReplacedTwoNodes [main=TestIdReplacedTwoNodes]: { TestIdReplacedTwoNodes, RowIds };
machine TestIdRangeEnds { start state S { entry { new RowIds((rule = IdAsWritten, deny = "", nodes = 2, before = 1, last = 1, inserts = 2, deletes = 1, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdRangeEnds [main=TestIdRangeEnds]: { TestIdRangeEnds, RowIds };
machine TestIdLarger { start state S { entry { new RowIds((rule = IdAsWritten, deny = "", nodes = 2, before = 0, last = 9, inserts = 6, deletes = 3, kills = 2, leaderRestarts = 1, replacements = 1, numbers = IdNumberEach)); } } }
test tcIdLarger [main=TestIdLarger]: { TestIdLarger, RowIds };
machine TestIdReach1 { start state S { entry { new RowIds((rule = IdAsWritten, deny = "R1 a range was seeded above the rows of an earlier process", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 0, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdReach1 [main=TestIdReach1]: { TestIdReach1, RowIds };
machine TestIdReach2 { start state S { entry { new RowIds((rule = IdAsWritten, deny = "R2 a plan of an ended session arrived", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 0, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdReach2 [main=TestIdReach2]: { TestIdReach2, RowIds };
machine TestIdReach3 { start state S { entry { new RowIds((rule = IdAsWritten, deny = "R3 a plan of an earlier process was applied", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 0, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdReach3 [main=TestIdReach3]: { TestIdReach3, RowIds };
machine TestIdReach4 { start state S { entry { new RowIds((rule = IdAsWritten, deny = "R4 a snapshot held a greater id than the counter", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 1, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdReach4 [main=TestIdReach4]: { TestIdReach4, RowIds };
machine TestIdReach5 { start state S { entry { new RowIds((rule = IdAsWritten, deny = "R5 an insert was refused at the end of its range", nodes = 1, before = 1, last = 1, inserts = 2, deletes = 0, kills = 0, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdReach5 [main=TestIdReach5]: { TestIdReach5, RowIds };
machine TestIdReach6 { start state S { entry { new RowIds((rule = IdAsWritten, deny = "R6 a replacement of the leader loses rows", nodes = 1, before = 2, last = 9, inserts = 2, deletes = 0, kills = 0, leaderRestarts = 0, replacements = 1, numbers = IdNumberEach)); } } }
test tcIdReach6 [main=TestIdReach6]: { TestIdReach6, RowIds };
machine TestIdReach7 { start state S { entry { new RowIds((rule = IdAsWritten, deny = "R7 a node that inserts is copied again after a replacement", nodes = 1, before = 2, last = 9, inserts = 2, deletes = 0, kills = 0, leaderRestarts = 0, replacements = 1, numbers = IdNumberEach)); } } }
test tcIdReach7 [main=TestIdReach7]: { TestIdReach7, RowIds };

// Hidden row ids: one rule removed (PSrc/RowIds.p)
machine TestIdSnapshotFirst { start state S { entry { new RowIds((rule = IdSnapshotFirst, deny = "", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 1, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdSnapshotFirst [main=TestIdSnapshotFirst]: { TestIdSnapshotFirst, RowIds };
machine TestIdSeedLatestOnly { start state S { entry { new RowIds((rule = IdSeedLatestOnly, deny = "", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 1, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdSeedLatestOnly [main=TestIdSeedLatestOnly]: { TestIdSeedLatestOnly, RowIds };
machine TestIdScansOnce { start state S { entry { new RowIds((rule = IdScansOnce, deny = "", nodes = 1, before = 2, last = 9, inserts = 2, deletes = 2, kills = 0, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdScansOnce [main=TestIdScansOnce]: { TestIdScansOnce, RowIds };
machine TestIdSeedWholeTable { start state S { entry { new RowIds((rule = IdSeedWholeTable, deny = "", nodes = 2, before = 0, last = 9, inserts = 3, deletes = 0, kills = 0, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdSeedWholeTable [main=TestIdSeedWholeTable]: { TestIdSeedWholeTable, RowIds };
machine TestIdNumberMoved { start state S { entry { new RowIds((rule = IdAsWritten, deny = "", nodes = 2, before = 0, last = 9, inserts = 2, deletes = 0, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberMoved)); } } }
test tcIdNumberMoved [main=TestIdNumberMoved]: { TestIdNumberMoved, RowIds };
machine TestIdSeedAtOpen { start state S { entry { new RowIds((rule = IdSeedAtOpen, deny = "", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 0, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdSeedAtOpen [main=TestIdSeedAtOpen]: { TestIdSeedAtOpen, RowIds };
machine TestIdSeedAtOpenReplaced { start state S { entry { new RowIds((rule = IdSeedAtOpen, deny = "", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 0, kills = 0, leaderRestarts = 0, replacements = 1, numbers = IdNumberEach)); } } }
test tcIdSeedAtOpenReplaced [main=TestIdSeedAtOpenReplaced]: { TestIdSeedAtOpenReplaced, RowIds };
machine TestIdCatchUpDoesNotWait { start state S { entry { new RowIds((rule = IdCatchUpDoesNotWait, deny = "", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 0, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdCatchUpDoesNotWait [main=TestIdCatchUpDoesNotWait]: { TestIdCatchUpDoesNotWait, RowIds };
machine TestIdSharedRange { start state S { entry { new RowIds((rule = IdSharedRange, deny = "", nodes = 2, before = 0, last = 9, inserts = 2, deletes = 0, kills = 0, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdSharedRange [main=TestIdSharedRange]: { TestIdSharedRange, RowIds };
machine TestIdReseeds { start state S { entry { new RowIds((rule = IdReseeds, deny = "", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 0, kills = 0, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdReseeds [main=TestIdReseeds]: { TestIdReseeds, RowIds };
machine TestIdCountsPastRange { start state S { entry { new RowIds((rule = IdCountsPastRange, deny = "", nodes = 2, before = 1, last = 1, inserts = 2, deletes = 0, kills = 0, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdCountsPastRange [main=TestIdCountsPastRange]: { TestIdCountsPastRange, RowIds };
machine TestIdOldSessionLives { start state S { entry { new RowIds((rule = IdOldSessionLives, deny = "", nodes = 1, before = 0, last = 9, inserts = 2, deletes = 0, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdOldSessionLives [main=TestIdOldSessionLives]: { TestIdOldSessionLives, RowIds };
machine TestIdSameNumber { start state S { entry { new RowIds((rule = IdAsWritten, deny = "", nodes = 2, before = 0, last = 9, inserts = 2, deletes = 0, kills = 0, leaderRestarts = 0, replacements = 0, numbers = IdNumberShared)); } } }
test tcIdSameNumber [main=TestIdSameNumber]: { TestIdSameNumber, RowIds };
machine TestIdSameNumberNoCheck { start state S { entry { new RowIds((rule = IdNoLeaderCheck, deny = "", nodes = 2, before = 0, last = 9, inserts = 2, deletes = 0, kills = 0, leaderRestarts = 0, replacements = 0, numbers = IdNumberShared)); } } }
test tcIdSameNumberNoCheck [main=TestIdSameNumberNoCheck]: { TestIdSameNumberNoCheck, RowIds };

// Second line of defence: a rule removed, and nothing fails
machine TestCatCommitNeverPublishes { start state S { entry { new Catalog((rule = CatCommitNeverPublishes, deny = "", statements = 2, ddls = 1, others = 1, alone = false)); } } }
test tcCatCommitNeverPublishes [main=TestCatCommitNeverPublishes]: { TestCatCommitNeverPublishes, Catalog };
machine TestCatNoBaseCheck { start state S { entry { new Catalog((rule = CatNoBaseCheck, deny = "", statements = 1, ddls = 1, others = 2, alone = false)); } } }
test tcCatNoBaseCheck [main=TestCatNoBaseCheck]: { TestCatNoBaseCheck, Catalog };
machine TestIdNoLeaderCheck { start state S { entry { new RowIds((rule = IdNoLeaderCheck, deny = "", nodes = 2, before = 0, last = 9, inserts = 2, deletes = 1, kills = 1, leaderRestarts = 0, replacements = 0, numbers = IdNumberEach)); } } }
test tcIdNoLeaderCheck [main=TestIdNoLeaderCheck]: { TestIdNoLeaderCheck, RowIds };
machine TestIdNumberMovedLater { start state S { entry { new RowIds((rule = IdAsWritten, deny = "", nodes = 2, before = 0, last = 9, inserts = 2, deletes = 1, kills = 1, leaderRestarts = 1, replacements = 0, numbers = IdNumberMovedLater)); } } }
test tcIdNumberMovedLater [main=TestIdNumberMovedLater]: { TestIdNumberMovedLater, RowIds };

// A session that changes synchronous_commit (PSrc/Levels.p)
machine TestLevelReference { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = ""; c.calls = 4; c.commits = 2; c.failovers = 1; c.waits = 1; new Levels(c); } } }
test tcLevelReference [main=TestLevelReference]: { TestLevelReference, Levels };
machine TestLevelThree { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = ""; c.calls = 4; c.commits = 3; new Levels(c); } } }
test tcLevelThree [main=TestLevelThree]: { TestLevelThree, Levels };
machine TestLevelRefused { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = ""; c.calls = 4; c.commits = 2; c.failovers = 1; c.refusals = 1; new Levels(c); } } }
test tcLevelRefused [main=TestLevelRefused]: { TestLevelRefused, Levels };
machine TestLevelLeads { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = ""; c.calls = 4; c.commits = 2; c.leads = true; c.failovers = 1; c.refusals = 1; c.waits = 1; new Levels(c); } } }
test tcLevelLeads [main=TestLevelLeads]: { TestLevelLeads, Levels };
machine TestLevelBack { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = ""; c.calls = 4; c.commits = 2; c.failovers = 1; c.breaks = 1; c.waits = 1; new Levels(c); } } }
test tcLevelBack [main=TestLevelBack]: { TestLevelBack, Levels };
machine TestLevelBackTwice { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = ""; c.calls = 4; c.commits = 2; c.failovers = 1; c.breaks = 2; new Levels(c); } } }
test tcLevelBackTwice [main=TestLevelBackTwice]: { TestLevelBackTwice, Levels };
machine TestLevelBackLeads { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = ""; c.calls = 4; c.commits = 2; c.leads = true; c.failovers = 1; c.breaks = 1; new Levels(c); } } }
test tcLevelBackLeads [main=TestLevelBackLeads]: { TestLevelBackLeads, Levels };
machine TestLevelOther { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = ""; c.calls = 2; c.commits = 1; c.failovers = 1; c.breaks = 1; c.others = 3; new Levels(c); } } }
test tcLevelOther [main=TestLevelOther]: { TestLevelOther, Levels };
machine TestLevelLarger { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = ""; c.calls = 8; c.commits = 5; c.failovers = 1; c.refusals = 2; c.breaks = 2; c.others = 2; c.waits = 2; new Levels(c); } } }
test tcLevelLarger [main=TestLevelLarger]: { TestLevelLarger, Levels };

// Situations that the rows above reach (PSrc/Levels.p)
machine TestLevelReach1 { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = "R1 a committed snapshot was refused because a 'local' commit that this node holds is on no majority"; c.calls = 2; c.commits = 1; c.waits = 1; new Levels(c); } } }
test tcLevelReach1 [main=TestLevelReach1]: { TestLevelReach1, Levels };
machine TestLevelReach2 { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = "R2 a client was told that its 'local' commit is lost"; c.calls = 2; c.commits = 1; c.failovers = 1; new Levels(c); } } }
test tcLevelReach2 [main=TestLevelReach2]: { TestLevelReach2, Levels };
machine TestLevelReach3 { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = "R3 a committed snapshot of a new connection was refused for a commit whose connection is gone"; c.calls = 2; c.commits = 1; c.breaks = 1; c.waits = 1; new Levels(c); } } }
test tcLevelReach3 [main=TestLevelReach3]: { TestLevelReach3, Levels };
machine TestLevelReach4 { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = "R4 a refusal left its position beside that of a commit"; c.calls = 2; c.commits = 2; c.failovers = 1; new Levels(c); } } }
test tcLevelReach4 [main=TestLevelReach4]: { TestLevelReach4, Levels };
machine TestLevelReach5 { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = "R5 a 'local' snapshot holds a commit of its own that is on no majority"; c.calls = 2; c.commits = 1; new Levels(c); } } }
test tcLevelReach5 [main=TestLevelReach5]: { TestLevelReach5, Levels };
machine TestLevelReach6 { start state S { entry { var c: tLevelConfig; c.rule = LevelAsWritten; c.deny = "R6 a node rewound between the wait and the snapshot, which lacks the commit"; c.calls = 2; c.commits = 1; c.failovers = 1; new Levels(c); } } }
test tcLevelReach6 [main=TestLevelReach6]: { TestLevelReach6, Levels };

// The text before finding 5 of #981, then one rule removed (PSrc/Levels.p)
machine TestLevelAsBefore { start state S { entry { var c: tLevelConfig; c.rule = LevelAsBefore; c.deny = ""; c.calls = 2; c.commits = 1; new Levels(c); } } }
test tcLevelAsBefore [main=TestLevelAsBefore]: { TestLevelAsBefore, Levels };
machine TestLevelAsBeforeNew { start state S { entry { var c: tLevelConfig; c.rule = LevelAsBefore; c.deny = ""; c.calls = 1; c.others = 1; new Levels(c); } } }
test tcLevelAsBeforeNew [main=TestLevelAsBeforeNew]: { TestLevelAsBeforeNew, Levels };
machine TestLevelHereLeavesNothing { start state S { entry { var c: tLevelConfig; c.rule = LevelHereLeavesNothing; c.deny = ""; c.calls = 2; c.commits = 1; new Levels(c); } } }
test tcLevelHereLeavesNothing [main=TestLevelHereLeavesNothing]: { TestLevelHereLeavesNothing, Levels };
machine TestLevelWaitsAsCommitted { start state S { entry { var c: tLevelConfig; c.rule = LevelWaitsAsCommitted; c.deny = ""; c.calls = 2; c.commits = 1; new Levels(c); } } }
test tcLevelWaitsAsCommitted [main=TestLevelWaitsAsCommitted]: { TestLevelWaitsAsCommitted, Levels };
machine TestLevelLocalReadDrops { start state S { entry { var c: tLevelConfig; c.rule = LevelLocalReadDrops; c.deny = ""; c.calls = 3; c.commits = 1; new Levels(c); } } }
test tcLevelLocalReadDrops [main=TestLevelLocalReadDrops]: { TestLevelLocalReadDrops, Levels };
machine TestLevelCreateAsDoesNotWait { start state S { entry { var c: tLevelConfig; c.rule = LevelCreateAsDoesNotWait; c.deny = ""; c.calls = 2; c.commits = 2; new Levels(c); } } }
test tcLevelCreateAsDoesNotWait [main=TestLevelCreateAsDoesNotWait]: { TestLevelCreateAsDoesNotWait, Levels };
machine TestLevelAlwaysMajority { start state S { entry { var c: tLevelConfig; c.rule = LevelAlwaysMajority; c.deny = ""; c.calls = 2; c.commits = 1; c.waits = 1; new Levels(c); } } }
test tcLevelAlwaysMajority [main=TestLevelAlwaysMajority]: { TestLevelAlwaysMajority, Levels };
machine TestLevelRefusalReplaces { start state S { entry { var c: tLevelConfig; c.rule = LevelRefusalReplaces; c.deny = ""; c.calls = 3; c.commits = 2; c.failovers = 1; new Levels(c); } } }
test tcLevelRefusalReplaces [main=TestLevelRefusalReplaces]: { TestLevelRefusalReplaces, Levels };
machine TestLevelLostIsReached { start state S { entry { var c: tLevelConfig; c.rule = LevelLostIsReached; c.deny = ""; c.calls = 2; c.commits = 1; c.failovers = 1; new Levels(c); } } }
test tcLevelLostIsReached [main=TestLevelLostIsReached]: { TestLevelLostIsReached, Levels };
machine TestLevelLostStays { start state S { entry { var c: tLevelConfig; c.rule = LevelLostStays; c.deny = ""; c.calls = 3; c.commits = 1; c.failovers = 1; new Levels(c); } } }
test tcLevelLostStays [main=TestLevelLostStays]: { TestLevelLostStays, Levels };
machine TestLevelGoneLeavesNothing { start state S { entry { var c: tLevelConfig; c.rule = LevelGoneLeavesNothing; c.deny = ""; c.calls = 2; c.commits = 1; c.breaks = 1; new Levels(c); } } }
test tcLevelGoneLeavesNothing [main=TestLevelGoneLeavesNothing]: { TestLevelGoneLeavesNothing, Levels };
machine TestLevelNewWaitsAsCommitted { start state S { entry { var c: tLevelConfig; c.rule = LevelNewWaitsAsCommitted; c.deny = ""; c.calls = 2; c.commits = 1; c.breaks = 1; new Levels(c); } } }
test tcLevelNewWaitsAsCommitted [main=TestLevelNewWaitsAsCommitted]: { TestLevelNewWaitsAsCommitted, Levels };
machine TestLevelKeepsHighest { start state S { entry { var c: tLevelConfig; c.rule = LevelKeepsHighest; c.deny = ""; c.calls = 2; c.commits = 1; c.failovers = 1; c.breaks = 1; c.others = 3; new Levels(c); } } }
test tcLevelKeepsHighest [main=TestLevelKeepsHighest]: { TestLevelKeepsHighest, Levels };
machine TestLevelNewIsTold { start state S { entry { var c: tLevelConfig; c.rule = LevelNewIsTold; c.deny = ""; c.calls = 2; c.commits = 1; c.failovers = 1; c.breaks = 1; new Levels(c); } } }
test tcLevelNewIsTold [main=TestLevelNewIsTold]: { TestLevelNewIsTold, Levels };
machine TestLevelIgnoresAck { start state S { entry { var c: tLevelConfig; c.rule = LevelIgnoresAck; c.deny = ""; c.calls = 2; c.commits = 1; new Levels(c); } } }
test tcLevelIgnoresAck [main=TestLevelIgnoresAck]: { TestLevelIgnoresAck, Levels };
machine TestLevelKeepsOneAck { start state S { entry { var c: tLevelConfig; c.rule = LevelKeepsOneAck; c.deny = ""; c.calls = 2; c.commits = 1; c.breaks = 1; c.others = 1; new Levels(c); } } }
test tcLevelKeepsOneAck [main=TestLevelKeepsOneAck]: { TestLevelKeepsOneAck, Levels };
machine TestLevelNewFirstOnly { start state S { entry { var c: tLevelConfig; c.rule = LevelNewFirstOnly; c.deny = ""; c.calls = 2; c.others = 1; new Levels(c); } } }
test tcLevelNewFirstOnly [main=TestLevelNewFirstOnly]: { TestLevelNewFirstOnly, Levels };
machine TestLevelNoOtherHistory { start state S { entry { var c: tLevelConfig; c.rule = LevelNoOtherHistory; c.deny = ""; c.calls = 2; c.commits = 1; c.failovers = 1; new Levels(c); } } }
test tcLevelNoOtherHistory [main=TestLevelNoOtherHistory]: { TestLevelNoOtherHistory, Levels };
machine TestLevelBaseNotChecked { start state S { entry { var c: tLevelConfig; c.rule = LevelBaseNotChecked; c.deny = ""; c.calls = 2; c.commits = 2; c.failovers = 1; new Levels(c); } } }
test tcLevelBaseNotChecked [main=TestLevelBaseNotChecked]: { TestLevelBaseNotChecked, Levels };
machine TestLevelPinNotChecked { start state S { entry { var c: tLevelConfig; c.rule = LevelPinNotChecked; c.deny = ""; c.calls = 2; c.commits = 1; c.failovers = 1; new Levels(c); } } }
test tcLevelPinNotChecked [main=TestLevelPinNotChecked]: { TestLevelPinNotChecked, Levels };
machine TestLevelNewTakesAtOnce { start state S { entry { var c: tLevelConfig; c.rule = LevelNewTakesAtOnce; c.deny = ""; c.calls = 3; c.commits = 1; c.breaks = 1; new Levels(c); } } }
test tcLevelNewTakesAtOnce [main=TestLevelNewTakesAtOnce]: { TestLevelNewTakesAtOnce, Levels };
machine TestLevelInsideAtCaller { start state S { entry { var c: tLevelConfig; c.rule = LevelInsideAtCaller; c.deny = ""; c.calls = 2; c.commits = 2; new Levels(c); } } }
test tcLevelInsideAtCaller [main=TestLevelInsideAtCaller]: { TestLevelInsideAtCaller, Levels };

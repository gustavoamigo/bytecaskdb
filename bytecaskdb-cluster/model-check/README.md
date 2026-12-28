# Models of the cluster design

The rules of three design documents, written as programs in
[P](https://p-org.github.io/P/) and checked before there is any code:

- `bytecaskdb-cluster/docs/cluster_design.md`
- `bytecaskdb-cluster/docs/failover_design.md`
- `bytecaskdb-sql-layer/docs/cluster_design.md`

They check the text, not an implementation. When the text changes, change the model
with it: its comments quote the sentences it follows.

## What each directory models

| Directory | What it is about | Evidence |
|---|---|---|
| `outcomes` | What `commit()` and `catch_up()` answer when messages are lost or late and processes restart | small instances, every order |
| `proof-outcomes` | Of the same: the outcomes of `commit()` are true, no plan is applied twice, and the position of a `catch_up()` is conclusive. For one leader that is not replaced | proof, any size |
| `following` | Pulling from the leader, vacuum, `members`, and replacing the leader by hand | small instances, every order |
| `failover` | Automatic failover: terms, naming a leader, reads, copies, adding and removing members, handing over, lost disks, a lost record, and going back to a cluster without failover | small instances, every order |
| `choosing` | Whether trying to find a leader ends: when a leader is given up, how long a named one is waited for, and nodes that cannot lead. Time is counted here, and nowhere else | small instances, every order |
| `proof-failover` | Every later leader has every commit that a leader knew to be committed, also while members are added and removed | proof, any size |
| `sql` | What a SQL connection sees, outdated reads when a client asks for them, the catalog, hidden row ids | small instances, every order |

The properties, what is assumed and what is not modelled are in the first comment of
`checks.txt` for `following`, `failover` and `choosing`, and of `Proof.p` for the proofs. For
`outcomes` they are in `PSrc/Cluster.p`, at its head and its end. For `sql` they are at
the head of each file in `PSrc/`, and `checks.txt` adds what is not modelled.

## What each kind of evidence says

- **A proof** (PVerifier, P's proof tool) holds for any number of nodes, requests,
  restarts and terms. It is by induction: each step keeps a set of invariants, and the
  promises follow from them. It says nothing about whether anything ever finishes.
- **"correct for any depth"** (PEx, P's exhaustive checker; `pex` in the third column of
  `checks.txt`) means that every order of the steps was tried, for the sizes that this
  row sets and from the state where it starts: three nodes most often, a few commits and a
  few failures. Some rows start after a fixed series of steps. It says
  nothing about larger ones. Two of the vacuum rules need five nodes before a check fails
  without them; `failover/PTst/FiveNodes.p` has them.
- **Sampled** (`check` in the third column of `checks.txt`) means that some thousands of
  random orders were tried. That finds mistakes and proves nothing.

A row that expects `ok` could also pass because the model is too weak to fail. Two kinds
of rows guard against that:

- **A rule taken out.** The row must then fail, with the property it names. In the proofs
  the same is done with the patches in `mutants/`: the invariant that a patch names must
  no longer be proven. That shows that the proof needs the rule. It is not a
  counterexample; those come from the other models.
- **A situation denied.** Rows that expect `bug:reach`, `bug:REACH`, `bug:happened` or
  `bug:R` and a number claim that something never happens, and must fail. They show that
  the model gets there.

Where a rule can be taken out and nothing fails, `checks.txt` says so, most often in a
section *Second line of defence*. For `proof-outcomes` the list is in the head of
`Proof.p`; it was checked by hand and `run.py` does not repeat it. `proof-failover` has no
such list.

## The rules, and what fails without each

These are the ones that matter most. `checks.txt` has every rule that is
modelled. "proof" marks a patch in the `mutants/` directory of the proof.

### Commit outcomes: `outcomes` and `proof-outcomes`

`OPEN` starts a node's session with the leader. `SETTLE` asks the leader what became of a
request.

| Rule | Where in the text | Where in the model | Fails without it | What goes wrong then |
|---|---|---|---|---|
| A plan is never sent again; the node asks what became of it | *Commit outcomes and lost replies* | `Cluster.p` LoseCall | `tcPlanSentAgain` | The write is applied twice when only the reply was lost. |
| SETTLE for a request that never arrived makes the leader refuse it later | *Commit outcomes and lost replies* | `Cluster.p` LeaderSettles | `tcSettleForgets`; proof: `settle_not_recorded` | NotApplied is reported, then the late plan arrives and is applied. |
| Each message carries the node's lowest open request number; the leader keeps the highest one it has received in that session | *Commit outcomes and lost replies* | `Cluster.p` HearLowest | `tcOlderNumberLowers`; proof: `lowest_goes_back` | A late request lowers it, and a plan already settled as NotApplied is applied. |
| SETTLE for a running request waits for it, also below the lowest number | *Commit outcomes and lost replies* | `Cluster.p` LeaderSettles | `tcLowestBeforeRunning`; proof: `settle_below_not_waited` | `catch_up()` goes on, a read shows no write, and the write is applied afterwards. |
| An OPEN names the session it replaces | *Commit outcomes and lost replies* | `Cluster.p` OpenArrives | `tcOpenNamesNothing`; proof: `late_open_ends_session` | A late OPEN ends the session in use, and a commit is Unknown though the leader knows its outcome. |
| An OPEN is answered once the earlier sessions' running requests have ended | *Commit outcomes and lost replies* | `Cluster.p` OpenArrives, AnswerOpen | `tcOpenAnswersAtOnce`; proof: `open_answered_early` | After a restart of the node a read shows no write, and the old process's commit is applied later. |
| A SETTLE in a session the leader does not know is Unknown | *Commit outcomes and lost replies* | `Cluster.p` LeaderSettles | `tcUnknownSessionSaysNotApplied`; proof: `unknown_session_not_applied` | A restarted leader reports NotApplied for a write that is in its log. |
| `catch_up()` settles every Unknown request before it asks for the position | *Commit outcomes and lost replies* | `Cluster.p` NextQuestion | `tcAskBeforeSettle`, `tcCatchUpWithoutSettle`; proof: `catch_up_without_settle` | The plan arrives after the position was taken: absent in the read, present later. |
| The leader checks that it is healthy first, and takes its position after | *Commit outcomes and lost replies* | `Cluster.p` LeaderLooks, AskEnds | `tcPositionFirst`; proof: `position_before_health` | A `resume()` in between brings back a write that the position does not have. |
| Only a `catch_up()` called after the Unknown counts, also when `wait()` completes it | *Commit outcomes and lost replies* | `Cluster.p` StartCatchUp, Succeed | `tcRunningCatchUpCounts`, `tcEarlierPositionCounts`; proof: `running_catch_up_counts` | A position from before the write passes for a conclusive one, and the write appears later. |

### Following, vacuum, and replacing the leader by hand: `following`

| Rule | Where in the text | Where in the model | Fails without it | What goes wrong then |
|---|---|---|---|---|
| The new list holds every marker Node::promote returned, and no other | *Replacing the leader by hand* | `Cluster.p` `SaveList()` and `Markers()` | `tcNotListed`, `tcLastMarker`, `tcAbandonedKept` | An abandoned node counts and a write shown absent is back, or nodes that are good or only behind do not count. |
| Only the leader answers | *Following the leader* | `Cluster.p` `Answers()` | `tcAnyoneAnswers` | The old leader, now a follower, answers a `catch_up()`, and the node misses writes the new leader has acknowledged. |
| The leader compares sequence and marker before it serves a pull | *Following the leader* | `Cluster.p` `Pull()` | `tcNoAheadCheck`, `tcNoMarkerCheck` | A node that has forked is not told, and keeps writes its leader never had. |
| A pull below the same member's earlier report is refused | *Following the leader* | `Cluster.p` `Pull()` | `tcLowerServed` | A restored directory is served from a log vacuumed since, and keeps a deleted key. |
| The leader vacuums to the lowest report; a silent member counts as 0 | *Vacuum and the entries a slow node still needs* | `Cluster.p` `RetainAfter()` | `tcSilentMemberIgnored`, `tcNewNodeNotCounted` | A member that was away, or a new one, misses a delete without an error. |
| Other nodes vacuum only to the value the leader sends, 0 at first | *Vacuum and the entries a slow node still needs* | `Cluster.p` `RetainAfter()` | `tcFollowerVacuumsFreely`, `tcFollowerFreeAtFirst` | When that node becomes leader, a slower node misses a delete that has been dropped. |
| A node and a leader whose member lists differ refuse each other | *Starting, adding and stopping nodes* | `Cluster.p` `Pull()` | `tcNoListCheck`, `tcListOnce` | A node with the old list becomes leader, takes a removed node back, and that one misses a delete. |
| A promotion's marker takes the sequence right after the node's position | *Starting, adding and stopping nodes* | `Cluster.p` `WriteMarker()` | `tcMarkerLeavesGap`, `tcMarkerLeavesGapLeads` | A node that ends in the gap with its own write is served as if only behind, and may lead. |
| Stop the old leader; it does not lead again | *Replacing the leader by hand* | `Cluster.p` `OfferReplacing()` and `MayStart()` | `tcLeaderNotStopped`, `tcOldLeaderStarts` | It goes on acknowledging writes that the new leader does not have, or answers `catch_up()` without the new ones. |
| Take the highest of the nodes that count by the list | *Replacing the leader by hand* | `Cluster.p` `CountsByTheList()` and `Choices()` | `tcAnyNode`, `tcTimedOutCounts`, `tcTimedOutLeftOut` | An acknowledged commit is lost, a write shown absent comes back, or a good node is thrown away. |
| A node with a note still counts, and is not asked | *Replacing the leader by hand* | `Cluster.p` `CountsByTheList()` | `tcNotedAsked`, `tcNotedAskedLoses` | A promoted node whose list was lost is ruled out for its own marker, and its commits with it. |
| A node promoted when no node counts gets no note | *Replacing the leader by hand* | `Cluster.p` `Note()` | `tcAbandonedNoted`, `tcAbandonedNotedAnywhere` | The abandoned node counts once a good one is repaired, leads, loses commits, and brings absent writes back. |
| Save the list before the promoted node serves; the old one holds until then | *Replacing the leader by hand* | `Cluster.p` `Promote()` and `SaveList()` | `tcServesEarly`, `tcServesEarlyLoses`, `tcOldListDropped` | The list is lost, and the promoted node is down or left out for its note. An abandoned node counts, and writes shown absent are back or commits are lost. |
| Drop all notes when the list is saved | *Replacing the leader by hand* | `Cluster.p` `SaveList()` | `tcNotesKept`, `tcNotesStayLoses` | An old note makes an abandoned node count, or leaves out a node that holds a commit. |
| A leader that cannot be started or reached: step 1, new list, not counted | *Replacing the leader by hand* | `Cluster.p` `StartFails()` and `InReach()` | `tcCannotStartCounts`, `tcOldListBack`, `tcOldListBackLoses` | It is chosen again and again; or, with the old list, it does not count after its repair and commits are lost. |
| Remove no directory in step 3; copy one node after another | *Replacing the leader by hand* | `Cluster.p` `Choose()` and `OfferCopies()` | `tcRemovedInStep3`, `tcCopiedAtOnce` | One lost disk takes the last database. |

### Automatic failover: `failover` and `proof-failover`

| Rule | Where in the text | Where in the model | Fails without it | What goes wrong then |
|---|---|---|---|---|
| A node adopts the term first, and only then reads its position | *Choosing a leader* | `World.p` PromiseTerm | `tcReportWithoutPromise` | The node still acknowledges a write to the old leader after its report, and the next leader lacks that commit. |
| A node without data promises nothing | *What a node keeps in memory* | `proof-failover/System.p` Node, ePromise | proof: `empty_node_promises` | A node that lost its disk completes a majority that knows nothing of the writes it had acknowledged. |
| A node never goes back on a promise, not even over a restart | *What a node keeps in memory* | `proof-failover/System.p` Node, eRestart | proof: `promise_forgotten` | It acknowledges to the old leader after the new one was chosen, and a commit is lost. |
| A leader is named only on promises from a majority | *Choosing a leader* | `World.p` CanWin | `tcOnePromise`; proof: `chosen_by_a_few` | The other two nodes had the commit, and a node without it leads. |
| Those that promised and do not rank higher than it are a majority of the members | *Choosing a leader* | `World.p` CanWin | `tcAnyPromised`; proof: `higher_rank_counted` | One that lacks a commit is named, though most of the members rank higher. |
| A node that cannot lead is compared like the others, and named only if no other can | *Choosing a leader* | `World.p` BestToName | `tcNameSick`, `tcNeverNamesThem`, `tcSickLeftOut` | A node with a full disk is named for ever, or nobody is, or the commit that only it has is lost. |
| Logs rank by the term of their last registered marker, then by sequence | *Which log is the best* | `World.p` Rank | `tcLongestLogWins`; proof: `longest_log_wins`, `any_marker_ranks` | An old leader with a long tail that nobody else has beats the log with the commit. |
| Entries from an unregistered marker on do not count for the marker below it, and a leader is named by compare-and-swap | *Which log is the best* | `World.p` Rank and Name | `tcBlindAndExtends`; proof: `named_twice` | With both rules gone, entries above the unknown marker beat an acknowledged commit. With one gone, no row of the model fails. |
| A log with an unregistered marker ranks by the last registered one, not lowest or highest | *Which log is the best* | `World.p` Rank | `tcUnknownMarkerLowest`, `tcUnknownMarkerHighest` | A log with the commit ranks below all, or an abandoned one ranks above all, and commits are lost. |
| Registering a marker is a compare-and-swap | *The term record* | `World.p` Register | `tcRegisterUnfenced`; proof: `registered_in_an_old_term`, `registered_twice` | A replaced leader registers its marker, and the next chooser trusts a history that nobody followed. |
| A leader has one call to the record at a time, and does not use the answer of one that it gave up | *The term record* | `World.p` UseList | `tcOldAnswerUsed`, `tcOldListForEver`; proof: `old_list_taken` | It is two changes of the members behind, and its majority has no node in common with the next leader's. |
| A leader never writes after `resume()`: it steps down | *Becoming the leader* | `World.p` WriteThrows and Resume | `tcResumeAndLead` | Its next commits follow a marker of no term, rank for nothing, and are lost. |
| Every plan of an earlier term has ended before a node is promoted | *Becoming the leader* | `World.p` MayPromote | `tcPlanOutlivesTerm`, `tcNameHung` | A write that hung is made after a read has shown that it never was. |
| A node calls `resume()` by itself, and takes a snapshot after it | *Following in a term* | `World.p` Resume | `tcResumeByHand`, `tcNoResumeSnapshot` | With another node away no commit is acknowledged, or the last one is not shown. |
| A commit counts once a majority holds it | *When a commit counts* | `World.p` Committed | `tcAckAlone`; proof: `acknowledged_by_a_few` | A leader acknowledges what only it holds, and dies. |
| The majority of a commit also holds the leader's own marker | *When a commit counts* | `World.p` Committed | `tcAckBeforeOwnMarker`; proof: `commit_below_the_marker` | An entry of an older term is acknowledged, and a log of a later term replaces it. |
| After a restart a node shows nothing until everything it recovered is committed | *What a read shows* | `World.p` Open | `tcReadAllAfterRestart` | Readers see a recovered write that is lost with the next leader. |
| A copy shows nothing newer until the committed position has reached it | *A node on an abandoned history* | `World.p` PutInPlace | `tcShownAtOnce` | The node promised a later term, swaps in a copy with a write that is not committed, and shows it. The next leader does not have it. |
| `catch_up()` is answered only after a majority confirms the term | `catch_up()` | `World.p` Answer | `tcAnswerUnconfirmed` | A replaced leader answers, and the read misses commits of the next leader. |
| Before that the leader settles the caller's requests, and then takes the end of its log | `catch_up()` | `World.p` QuestionArrives | `tcNoSettle`, `tcAnswerKnownCommit`, `tcAnswerCommitted`, `tcAnswerPositionLast` | A read finds a write absent that is committed later, or misses one that was acknowledged. |
| `wait()` goes by what is shown, and compares markers | *What a read shows* | `World.p` WaitForBase | `tcWaitOnHeld`, `tcWaitBySequence`, `tcWaitBelow` | It returns `Reached` for a write that is lost, or `OtherHistory` for one that is only late. |
| A copy is given up before the node leads or ingests | *A node on an abandoned history* | `World.p` GiveUpCopy | `tcCopyKeptOnLead`, `tcCopyKeptOnIngest`, `tcCopyKeptOnThrow`; proof: `copy_over_an_ingest`, `copy_kept_when_ingest_throws` | The old copy later replaces a directory with a newer acknowledged commit. |
| A copy is of one directory | *A node on an abandoned history* | `World.p` CopiesFrom | `tcCopyOfTwoDirectories`, `tcCopyOfTwoDirectoriesRestart` | A log with parts of two histories, which no marker shows. |
| Each rename is synced before the node does anything else | *A node on an abandoned history* | `World.p` PutInPlace; Dirs.p | `tcRenamesUnsynced` | A power cut brings the old log back after the node has reported a write that was acknowledged. |
| The bound for vacuum is 0 again after a swap | *Vacuum under failover* | `World.p` PutInPlace | `tcBoundKept` | With five nodes, a node vacuums by a bound of another history, leads, and a node below it misses a delete. |
| The leader uses only positions reported in this term | *Vacuum under failover* | `World.p` StepDown and RetainAfter | `tcReportsKept` | With five nodes, a leader that leads again vacuums past a node that was copied to another history since. |
| The leader changes the list only when a majority of it holds its marker and all that is committed | *Adding and removing members* | `World.p` MayChange | `tcChangeBeforeMarker`, `tcChangeBeforeAcked`, `tcCommittedGoesBack`; proof: `change_below_the_marker`, `change_forgets_committed` | After the next change a majority elects that has no node with the commit. |
| One node at a time, by compare-and-swap, and never the leader itself | *Adding and removing members* | `World.p` ChangeList | `tcTwoAtOnce`, `tcChangeUnfenced`, `tcLeaderRemovesItself`; proof: `changed_by_more_than_one`, `changed_without_comparing`, `changed_in_an_old_term` | Two lists have majorities without a node in common. |
| A majority of the next list holds the same | *Adding and removing members* | `World.p` HoldsNext | `tcWithoutNext`, `tcNextAtCall` | The leader can neither commit nor change the list again. |
| Only the members in the record promise, are named and are counted | *Adding and removing members* | `World.p` ListOf and Served | `tcRemovedPromises`, `tcJoinerPromises`, `tcRemovedCounted`, `tcJoinerCounted`, `tcElectOnFirstList`; proof: `chosen_by_another_list`, `committed_on_another_list` | A majority counts that the next one does not meet. |
| A node that is added begins with a copy, whatever its directory holds | *Adding a node* | `World.p` Served | `tcJoinerKeepsDirectory`, `tcJoinerBelowCopy`, `tcEarlierCopyCounts` | Nothing held back vacuum while it was out, and it misses a delete. |
| Vacuum waits for a node that is being added, by what it reports in pulls | *Vacuum under failover* | `World.p` CountsOutside | `tcJoinerUnbounded`, `tcJoinerRaised` | The same. |
| The leader forgets a node only when no swap is open | *Removing a node* | `World.p` MayForget | `tcForgetsAtOnce` | The swap lands after a vacuum, and the member misses a delete. |
| Before it hands over a leader refuses plans, and waits until its whole log is committed and the chosen node has it | *Handing over to a chosen node* | `World.p` RaiseToHandOver | `tcHandoverEarly`, `tcHandoverUncommitted`, `tcHandoverTakesPlans`, `tcHandoverTakenLate` | A planned change of the leader loses a write, or the chosen node cannot win. |
| One that answered `NotLeading` does not lead in that term | *Handing over to a chosen node* | `World.p` HasQuit | `tcHandoverLeadsAgain` | An operator stops a node that leads. |
| Take the majority of logs that agree the furthest | *If the record or a majority of the disks is lost* | `World.p` BestMajorities | `tcLostAnyMajority` | The operator promotes a node that lacks an acknowledged commit. |
| A chosen node that cannot lead: take the same majority, not a list | *If the record or a majority of the disks is lost* | `World.p` CannotLead | `tcLostByList` | Its list has a marker nobody followed. The node with the commit does not count and is emptied. |
| Of the last two lists, take the one with an odd number of nodes | *If the record or a majority of the disks is lost* | `World.p` ListsToTry | `tcLostLastList`, `tcLostListBefore`, `tcLostOlderList` | No majority of the list that was taken agrees on the commit. |
| When failover is started, no member that is behind keeps its data | *Starting to use failover* | `World.p` StartToUseFailover | `tcStartBehind`, `tcStartAlone` | No marker is registered yet, so it ranks like the others and is named without a commit. |
| Before going back `catch_up()` succeeds on every member | *Going back to a cluster without failover* | `World.p` GoBack | `tcBackByPosition` | The leader is new and shows less than what was acknowledged. A node without that is promoted. |

### Whether trying ends: `choosing`

| Rule | Where in the text | Where in the model | Fails without it | What goes wrong then |
|---|---|---|---|---|
| The wait for a named node doubles for each term without a marker, as the record shows them | *Giving up on a leader* | `Trying.p` Wait and Gaps | `tcFixedWait`, `tcInMemory`, `tcInMemoryTerms` | A leader that needs longer is replaced for ever. |
| It counts the last twelve terms, not those since the last marker | *Giving up on a leader* | `Trying.p` Gaps | `tcFullLeadsMarker`, `tcTermsSinceMarker` | A leader whose disk is full registers and fails, and makes the wait short again for the others. |
| A term that has no leader is not raised, and any member goes on with it | *Choosing a leader* | `Trying.p` GoesOn | `tcRaisesUnnamed`, `tcOthersNever` | Two choosers replace each other's term for ever, or nobody goes on after the first one stopped. |
| A node asks the others before it raises the term, and only their last answers count | *Giving up on a leader* | `Trying.p` AsksAndRaises | `tcRaisesAlone`, `tcOldAnswers` | One node that does not hear a healthy leader replaces it. |
| Only a member that has data and can write raises the term | *Giving up on a leader* | `Trying.p` CanTell | `tcDegradedThreeRaises`, `tcStuckThreeRaises`, `tcEmptyRaises`, `tcDegradedAwayTells` | Terms and markers grow without end, and nobody else could lead. |
| A leader that reaches no majority answers no pull | *Giving up on a leader* | `Trying.p` Withholds | `tcLinksAnswers`, `tcHubSaysItLeads` | It is never given up by those that still reach it, and can commit nothing. |
| A pull of a node that could not write does not count | *Giving up on a leader* | `Trying.p` Pull | `tcDegradedPulls`, `tcFullPulls`, `tcDegradedPulled` | The same. |
| A pull that was refused before the leader had registered counts, and so does one of a node that is being copied | *Giving up on a leader* | `Trying.p` Register and Pull | `tcRefusedForgotten`, `tcCopiedNoRequests` | A healthy leader is replaced. |
| A refusal counts as hearing the leader, a part of a copy does not | *Giving up on a leader* | `Trying.p` Pull | `tcCopiedSlices`, `tcPartsCount` | A healthy leader is replaced during a copy, or one that can commit nothing is not. |
| A new leader answers pulls at once, and takes no plan before a majority has pulled | *Giving up on a leader* | `Trying.p` Register | `tcHubFromStart`, `tcHubTakesPlans` | It is the best alone each time, and is named again and again. |
| A leader whose write hangs answers no pull | *Giving up on a leader* | `Hearing.p` | `tcPullsHangEmpty`, `tcPullsHangEntries` | It is heard, and never given up. |
| A waiting pull is answered after a quarter of `leader_timeout` at the latest | *Giving up on a leader* | `Hearing.p` | `tcPullsWholeTimeout`, `tcPullsWhenThereIs` | A quiet leader is given up. |
| A node says if it cannot lead, and a marker that it ingests does not change that | *Choosing a leader* | `Trying.p` CannotLead | `tcHangsCan`, `tcFullLeadsCan`, `tcAbandonedCan`, `tcTermsFiveTies`, `tcTermsFiveStep` | Nodes that cannot lead are named for ever, one or two in turn. |
| If none can lead, all are named in turn | *Choosing a leader* | `Turns.p` Turn | `tcTurnsNot`, `tcTermsNever`, `tcNobodyCanNever`, `tcTermsByPlace` | The same one is named each time, though another one is well again. |

### The SQL layer on a node: `sql`

| Rule | Where in the text | Where in the model | Fails without it | What goes wrong then |
|---|---|---|---|---|
| After an Unknown the node takes no new snapshot before a `catch_up()` begun since succeeds | *What a connection must see* | `Connection.p` `mustCatchUp()` | `tcConnNothingAfterUnknown` | An INSERT gets 08007, the next read shows no row, the INSERT arrives late and the client's second one too: two rows. |
| The same after a start | *What a connection must see* | `Connection.p` `nodeStarts()` | `tcConnNodeForgets` | The node stops with an INSERT on its way, reads at once after its start and shows no row: two rows. |
| It holds for every connection of the node, not only the one that got 08007 | *What a connection must see* | `Connection.p` `mustCatchUp()` | `tcConnOnlyItsOwn` | The pool hands out another open connection, which shows no row, and the client inserts again. |
| The node keeps the leader's position when a catch-up ends early | *What a connection must see* | `Connection.p` `catchUpEnds()` | `tcConnAsksAgain`, `tcConnCancelDropsAsked` | Each call asks for a newer position, so a node further behind than the limit refuses every read. |
| A kept position does not serve an Unknown that came after it was asked for | *What a connection must see* | `Connection.p` `nodeMustCatchUp()` | `tcConnKeptForLaterUnknown` | The read after an 08007 uses a position from before the INSERT and shows no row: two rows. |
| How long a wait before a snapshot may take is limited, on by default | *What a connection must see* | `Connection.p` `waitsMayEnd()` | `tcConnNoLimit` | The leader stays away, and a read without a deadline never returns. |
| A cancel request ends such a wait | *What a connection must see* | `Connection.p` `waitMayRunOut()` | `tcConnCancelDoesNotEndWaits` | With the limit turned off, a user who cancels a read still waits for a leader that stays away. |
| A stop of the server ends the waits, not only `close()` | *What a connection must see* | `Connection.p` `waitsMayEnd()` | `tcConnStopDoesNotEndWaits` | The server calls `close()` after its statements return, a waiting read does not return, and the server never stops. |
| Committed with here = false leaves a position that the connection's next snapshot waits for | *What a connection must see* | `Connection.p` `committed()` and `leavesPosition()` | `tcConnForgetsNotHere` | A connection does not see its own commit. |
| A refusal with here = false leaves its position too | *What a connection must see* | `Connection.p` `refused()` | `tcConnRefusalLeavesNothing` | The retry starts before the node has what refused it, and loses to the same commit again. |
| A commit that wrote nothing leaves no position | *What a connection must see* | `Connection.p` `committed()` | `tcConnLockLeaves` | After SELECT FOR UPDATE and COMMIT the leader dies, and the connection's next read is refused for nothing. |
| A new connection waits for running commits and for refused statements that are run again | *What a connection must see* | `Connection.p` `settleWhatItWaitsFor()` and `whatIsReachedIsForgotten()` | `tcConnNewNotForRetry` | A refused INSERT commits on its second attempt after the new connection read no row: two rows. |
| The node keeps the highest position of commits it has not reached, for new connections | *What a connection must see* | `Connection.p` `nodeKeeps()` | `tcConnKeepsNothing` | A commit whose connection is gone returns, a new connection shows no row, and the client inserts again. |
| OtherHistory for a commit's position refuses the call once, with 58000 | *What a connection must see* | `Connection.p` `positionIsLost()` | `tcConnLostIsReached` | An embedded caller is not told that a replacement of the leader lost its commit. |
| bytecask.outdated_reads is taken only with no savepoint open | *Reads on a node that cannot settle a commit* | `OutdatedReads.p` `txnSteps()` | `tcOutSavepointWrites` | RELEASE brings READ WRITE back, and the transaction writes on an outdated snapshot. |
| The published catalog is only ever replaced by a newer version | *Seeing another node's schema changes* | `Catalog.p` `act()`, step CatPublish | `tcCatPinStoresAny` | A slow `pin()` puts an older catalog over a newer one. |

## Running the checks

```
bytecaskdb-cluster/model-check/run.py                    # everything
bytecaskdb-cluster/model-check/run.py failover           # one model
bytecaskdb-cluster/model-check/run.py failover tcCommits # one check, with its output
```

It exits with 1 if any row is not as expected. It builds in
`build/cluster-model-check/` and leaves nothing here. `failover` alone takes about two
and a half hours. One exhaustive check may use 4 GB, and one runs for every four cores, so
limit the memory of the whole run on a machine that does other work.

CI does not run it. It needs:

- P 3.1.0: `dotnet tool install --global P --version 3.1.0` (.NET SDK 8);
- a JDK 17 and Maven, for PEx;
- for the two proofs, [UCLID5](https://github.com/uclid-org/uclid) 0.9.5 as `uclid` and
  [Z3](https://github.com/Z3Prover/z3) 4.12.2 as `z3` on the `PATH`, with Z3's Java
  library on `LD_LIBRARY_PATH`.

`run.py` works around three things in P 3.1, each explained where it does: the verifier can
hang on long output, its time limit is read in the wrong unit, and it accepts proofs that
leave an invariant unchecked at the start. For the last one it reads the proof itself and
fails if an invariant is not covered, and it checks that `false` cannot be proven.

To read a counterexample, run the one check. For an exhaustive one the trace is
`build/cluster-model-check/<model>/PCheckerOutput/pex-<check>/PEx/*.txt`: its `<PrintLog>`
lines are the steps in order, and `<ErrorLog>` names the property.

## Changing a model

- Quote the sentence of the text next to the step that follows it.
- A new rule gets a row that fails without it, or a line that says that nothing does.
- Name a sampled test so that no other test's name starts with it: `p check -tc` takes a
  prefix.
- Give a proof's `using` only what is proven above it. `run.py` refuses anything else.

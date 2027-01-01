# ByteCaskDB Cluster — Correctness Contract

What `bytecaskdb-cluster` (and the SQL layer running on a cluster `Node`)
guarantees, and what it does not. *Definitions* and *Conditions* come first,
then one table per area, and finally *Model and proof assumptions* tracing
every assumption made by the P models and PVerifier proofs back to its backing
contract row or test.

The test for every sentence here: if it could change while every guarantee
stays the same, it is mechanism and belongs in
[`bytecaskdb-cluster/docs/cluster_design.md`](docs/cluster_design.md) or
[`bytecaskdb-sql-layer/docs/cluster_design.md`](../bytecaskdb-sql-layer/docs/cluster_design.md),
not here. The engine's own guarantees, which this package builds on, are in
[`CONTRACT.md`](../CONTRACT.md); the SQL layer's single-node guarantees are in
[`bytecaskdb-sql-layer/CONTRACT.md`](../bytecaskdb-sql-layer/CONTRACT.md).

Each row's `Proved by` cell names what fails if the guarantee is broken using
strict machine-checked tokens (`scripts/check_cluster_contract.py`):

- `` `model:tcName` `` — a PEx/PChecker test case in `bytecaskdb-cluster/model-check/<model>/checks.txt` and `PTst/*.p`
- `` `proof-*:InvariantName` `` — an invariant, lemma, or theorem in `bytecaskdb-cluster/model-check/proof-*/PSrc/Proof.p`
- `` `proof-*:mutant:name` `` — a mutant patch in `bytecaskdb-cluster/model-check/proof-*/mutants/<name>.patch`
- `"Catch2 test"` — an existing Catch2 test in the repository
- `` `scripts/...` `` — a repository verification script
- `not verified` — specified in the design doc and not yet proved by a model, proof, or implementation test

A change to a guarantee is named in the pull request that makes it: added,
widened, narrowed, or removed.

---

## Definitions

**Term**: a monotonically increasing integer numbering one leader epoch in
`TermRecord`. Each term has at most one leader and at most one registered
`ChangeMarker`.

**Term record (`TermRecord`)**: the cluster metadata held in `TermStore`:
current `term`, current `leader` (empty until named), registered `markers`
(`term -> ChangeMarker`), voting `members`, `previous` members before the last
change, `next_node_number`, and permanent `node_numbers` (`member id -> slot`).

**Has data**: a node whose data directory holds a complete database (not empty
or mid-copy).

**Committed position**: the highest sequence held (along with the current
leader's own registered marker) by a majority of voting `members`. Nothing up
to it is undone by any failover.

**Shown**: the state visible through `Node::snapshot()`, always at or below the
committed position and never moving backwards.

**`Position`**: a pair `{sequence, marker}` naming one point in one database
history.

**`Ack::Caller`** (default): durability level satisfied once a write is synced
on the leader and (when `here = true`) synced on the calling node. Visible in
the calling node's `db()->snapshot()`; not guaranteed to survive every failover
until promoted to a majority.

**`Ack::Majority`**: durability level satisfied once a write and the leader's
own registered marker are synced on a majority of voting `members`. Survives
every failover and visible in `Node::snapshot()`.

**Orphaned commit**: a SQL statement whose client socket disconnected while its
commit was in flight or while retrying an autocommit refusal, tracked until its
commit/retry completes.

**Node number (`Node::node_number()`)**: a member's permanent opaque slot
(`1..32,767`) allocated monotonically in `TermRecord::node_numbers`, never
reused after removal.

---

## Conditions

What the cluster package assumes of its environment, `TermStore`, `Transport`,
storage, and operator. The guarantees in this document hold when these do.

| Condition | What is required | If it does not hold | Proved by |
|---|---|---|---|
| **Linearizable CAS `TermStore`** | `TermStore::read` returns every `swap` that returned `Swapped::Yes` and all that an earlier `read` saw; `TermStore::swap` succeeds only if the record is still at `version`. The record is never restored from a backup and is recreated only with every node and controller stopped. | Restoring an old record lets a superseded leader back in and loses committed writes. | `failover:tcRecordRestored`, `failover:tcLostChooserRuns` |
| **Authenticated, at-most-once `Transport`** | Only nodes of this cluster and its controller reach `Node::handle`, with authenticated peer identities (`from`). Requests are delivered at most once (or never), and replies match their exact request (no late replies to earlier requests). Symmetric links are not assumed. | Duplicate delivery can re-apply an evicted or released request; unauthenticated peers can read/write any key or forge reports. | `outcomes:tcTransportDeliversTwice`, `outcomes:tcAnsweredNumberReleasedTransportDeliversTwice`, `outcomes:tcRunningNumberTakenTransportDeliversTwice`, `failover:tcTwiceCommits`, `failover:tcTwiceCatchUp` |
| **One running process per node id; no backup restores** | At most one live process runs under a given member `id`. A replaced machine stops its old instance for good before reusing the `id`. A node never starts from an older filesystem backup of its data directory. | Two live processes under one `id` cancel each other's sessions and turn known commits into `Unknown`; a restored backup reports less than it previously acknowledged and breaks quorum safety. | `outcomes:tcOneIdNeedlessUnknown`, `outcomes:tcOneIdWithoutEnd`, `outcomes:tcOneIdSafe`, `failover:tcOldMachineReturns`, `failover:tcOldMachineEmptied`, `failover:tcBackupUsed` |
| **Durable local storage** | Bytes confirmed by `fdatasync` and synced directory entries persist across crashes, or the whole disk is lost (`CONTRACT.md`, *Conditions*). | Silent loss of synced writes or directory renames violates quorum intersection. | n/a: an assumption of local storage |
| **Data directory inside a mount point** | `dir` passed to `Node::open` is a subdirectory inside its mount point (not a mount root itself) so sibling `.copy-*` renames stay on one filesystem. | Sibling directory `rename()` fails with `EBUSY` or `EXDEV`. | n/a: an environment requirement (validated at `Node::open`, currently `not verified`) |
| **Cluster size limits never lowered** | `max_key_bytes`, `max_value_bytes`, and `max_plan_bytes` are only raised (followers upgraded before the leader), never lowered below the leader's limits. | Followers would refuse to ingest entries already committed by the leader. | n/a: an operational rule (enforced by leader pull refusal, currently `not verified`) |
| **No safety rule uses a clock** | Clocks and timeouts affect liveness only; arbitrary delays or clock skew never compromise safety. | If a safety rule rested on a lease or timeout, a paused leader could corrupt or fork committed history. | `failover:tcCommits`, `proof-failover:safety` |

---

## Package guarantees

### Commit durability and `Ack`

| Guarantee | Proved by |
|---|---|
| **One order of commits.** One leader commits writes per term, and every node applies the same log in the same order. | `failover:tcCommits`, `failover:tcCommitsInParts`, `proof-failover:A1_one_history`, `proof-failover:A1_leading` |
| **`Ack::Majority` survives every failover.** A write acknowledged with `Ack::Majority` is synced (together with the leader's own registered marker) on a majority of voting `members`. Every later leader holds it and everything below it. | `failover:tcCommits`, `failover:tcFourTerms`, `failover:tcRestart`, `failover:tcDiskLoss`, `failover:tcAckAlone`, `failover:tcAckBeforeOwnMarker`, `proof-failover:A1_before`, `proof-failover:A1_in_log`, `proof-failover:A1_shown`, `proof-failover:A1_reached`, `proof-failover:A1_leading`, `proof-failover:mutant:acknowledged_by_a_few`, `proof-failover:mutant:commit_below_the_marker` |
| **`Ack::Caller` local durability and crash survival.** Under `Ack::Caller` (default), a `Committed` reply with `here = true` is synced on the leader and the calling node (`db()->durable_sequence() >= at.sequence`, immediately visible in `db()->snapshot()`): 2 durable copies from a follower (on 3 nodes, survives a single-node crash when the controller names the highest-ranked promising node; on 5+ nodes, does not guarantee surviving a leader crash if a majority of other nodes promises without the caller) and 1 local copy on the leader (or when `here = false`), which may be lost if the leader crashes before a follower pulls it. | not verified |
| **`Ack::Majority` promotes earlier `Ack::Caller` writes.** Any subsequent `Ack::Majority` commit promotes every earlier `Ack::Caller` write in the same log to majority-committed. | not verified |
| **Read your own writes.** When `commit()` returns `Committed` with `here = true`, every subsequent `snapshot()` (for `Ack::Majority`) or `db()->snapshot()` (for `Ack::Caller`) on that node sees the write. | `outcomes:tcLostReplies`, `outcomes:tcHereWithoutWait`, `failover:tcReads` (`Ack::Majority`; `Ack::Caller` is not verified) |
| **Bounded uncommitted writes on the leader.** Uncommitted writes above `max(committed, leader_marker_seq)` are capped by `max_uncommitted_writes` and `max_uncommitted_bytes` (excluding the promotion marker itself); when at the cap, `commit()` waits up to its deadline or returns `NotApplied`. | not verified |
| **Snapshot isolation across nodes.** A plan built from a snapshot gives snapshot isolation across the cluster (and guards check read keys/ranges); away from the leader a `Snapshot` base is checked by its read point (`sequence()`, `marker()`), which refuses strictly more than a local `Snapshot` check and never accepts what the leader would refuse. A plan without a base stays without one. | `failover:tcBase`, `failover:tcBaseTwoWrites`, `failover:tcBaseHung` (read-point equivalence & Elle cluster run are not verified) |

### Outcomes and sessions

| Guarantee | Proved by |
|---|---|
| **Honest outcomes: `NotApplied`, `Conflict`, and `TooOld` are never applied.** A request answered `NotApplied`, `Conflict`, or `TooOld` is never applied to the database before or after the reply. | `outcomes:tcLostReplies`, `outcomes:tcLostIsConflict`, `outcomes:tcThrowIsNotApplied`, `outcomes:tcHereFalseIsNotApplied`, `proof-outcomes:P1_reply`, `proof-outcomes:P1_settled`, `proof-outcomes:mutant:throw_is_refused` |
| **At-most-once application; a plan is never resent.** A plan is sent at most once and never given to `apply_batch` twice; lost replies are resolved by `SETTLE(session, request)`. | `outcomes:tcPlanSentAgain`, `outcomes:tcAcceptInTwoSteps`, `proof-outcomes:P2_once` |
| **`Committed` is applied.** Every request answered `Committed` is present in the leader's durable log. | `outcomes:tcAnswerBeforeSync`, `proof-outcomes:P3_reply`, `proof-outcomes:P3_settled` |
| **Settling an unseen request prevents late application.** Once a request that never arrived is settled as `NotApplied`, any late arrival of that plan is refused with `NotApplied` and never applied. | `outcomes:tcSettleForgets`, `outcomes:tcReachPlanAfterSettle`, `proof-outcomes:P1_settled`, `proof-outcomes:mutant:settle_not_recorded` |
| **Bounded leader-side outcome memory.** Per-session outcome memory stays bounded by `max_session_outcomes` even under unsettled `Unknown`s; evicting older settled or completed outcomes never allows a late copy of an evicted plan to be applied (`NotApplied`), and never evicts a running request. | `outcomes:tcUnsettledUnknown`, `outcomes:tcUnsettledUnknownThrown`, `outcomes:tcForgetsWithCatchUp`, `outcomes:tcEvictForgetsNumber`, `outcomes:tcLetGoSaysNotApplied`, `outcomes:tcLowerNumberTaken`, `outcomes:tcPassedWhileRunningIsKept`, `proof-outcomes:P1_settled`, `proof-outcomes:P7_known`, `proof-outcomes:mutant:evict_forgets_number`, `proof-outcomes:mutant:lower_number_not_refused`, `proof-outcomes:mutant:settled_number_released` |
| **`SETTLE` waits for running requests even after eviction.** A `SETTLE` for an in-flight request waits for it to finish rather than returning `Unknown` or `NotApplied`, even if earlier outcomes in its session were evicted; a `SETTLE` for an evicted non-running request or in an unknown/ended session returns `Unknown`. | `outcomes:tcEvictedBeforeRunning`, `outcomes:tcSettleIgnoresRunning`, `outcomes:tcUnknownSessionSaysNotApplied`, `outcomes:tcNotLeaderSaysNotApplied`, `proof-outcomes:P5_settled`, `proof-outcomes:mutant:settle_below_not_waited`, `proof-outcomes:mutant:settle_ignores_running`, `proof-outcomes:mutant:unknown_session_not_applied`, `proof-outcomes:mutant:ended_session_not_applied` |
| **Session isolation and draining across reconnects and restarts.** Once a node opens a new session with the leader, no request from its earlier sessions is accepted or applied afterwards (except a previously thrown write later recovered by `resume()`), and stale or concurrent session-open attempts never disrupt the node's active session. | `outcomes:tcOpenNamesNothing`, `outcomes:tcTwoOpensAtOnce`, `outcomes:tcRefusalHidesId`, `outcomes:tcOpenSentAgain`, `outcomes:tcPlanBeforeOpenAnswered`, `outcomes:tcOpenEndsNothing`, `outcomes:tcOpenAnswersAtOnce`, `outcomes:tcOpenEndsWhenAnswered`, `outcomes:tcOpenWaitsForLastOnly`, `outcomes:tcOpenIgnoresThrowing`, `proof-outcomes:P4_opened`, `proof-outcomes:P7_known`, `proof-outcomes:mutant:late_open_ends_session`, `proof-outcomes:mutant:open_answered_early`, `proof-outcomes:mutant:open_sent_twice`, `proof-outcomes:mutant:plan_before_open_answered`, `proof-outcomes:mutant:two_opens_at_once`, `proof-outcomes:mutant:session_replaced_unasked` |
| **Refusals (`Conflict`, `TooOld`) and write-nothing plans reflect a majority-confirmed state.** Under both `Ack::Caller` and `Ack::Majority`, `Conflict`, `TooOld`, and a write-nothing `Committed` are answered only against a majority-confirmed committed state of the current leader, and for refusals the calling node waits until `snapshot()` shows `at` (else `here = false`); if confirmation fails before the deadline, the answer is `NotApplied`. | `outcomes:tcConflictReply`, `outcomes:tcConflictWithoutWait`, `outcomes:tcConflictPositionFirst`, `outcomes:tcConflictWithUnpublished`, `failover:tcRefusal`, `failover:tcRefusalRestart`, `failover:tcRefusalUnconfirmed`, `failover:tcRefusalUncommitted`, `failover:tcRefusalKnownCommit`, `failover:tcRefusalCheckedLast` |
| **Degraded leader and `apply_batch` exceptions.** A degraded leader returns `NotApplied` without calling `apply_batch`; once `apply_batch` is called, `std::invalid_argument` returns `NotApplied` and any other exception returns `Unknown` (even if the engine later resumes). | `outcomes:tcFailedSync`, `outcomes:tcDegradedTakesPlan`, `outcomes:tcThrowIsNotApplied`, `proof-outcomes:P1_reply`, `proof-outcomes:mutant:throw_is_refused` |
| **Leader validates its own plans against `NodeOptions` and engine limits before `apply_batch`.** Oversized keys, values, or plans above `max_plan_bytes` throw `std::invalid_argument` with nothing written. | not verified |

### `snapshot()`, `db()`, `wait()`, and `catch_up()`

| Guarantee | Proved by |
|---|---|
| **`snapshot()` shows committed writes only and never goes back.** `Node::snapshot()` returns only majority-committed writes, never shows half a plan, never regresses, and throws while the node has nothing to show (including after a restart until a committed position reaches everything recovered, or in `NodeState::Refused`). | `failover:tcReads`, `failover:tcReadsThreeTerms`, `failover:tcReadsLateSlice`, `failover:tcReadsAndLoss`, `failover:tcReadsIngestThrows`, `failover:tcReadLiveState`, `failover:tcForkedLearns`, `failover:tcLearnWithoutIngest`, `failover:tcKeepUnshown`, `failover:tcShownAtOnce`, `failover:tcReadAllAfterRestart`, `failover:tcShowBelowRecovered` |
| **`db()` exposes latest local durable state and survives swap/rewind safely.** `Node::db()` returns `std::shared_ptr<const bytecask::DB>`; on rewind or directory swap it is replaced and the old handle throws `DbClosed` while already-taken snapshots, iterators, and values remain readable. | `failover:tcBase`, `failover:tcBaseRestart`, `failover:tcBaseLoss` (`DbClosed` & handle lifetime in C++ are not verified) |
| **Plans and `wait(..., Ack::Majority)` on `db()->snapshot()`.** If a plan built on `db()->snapshot()` returns `Committed` (`Ack::Majority`), everything the snapshot held is in the same history before the plan; if `wait(pos, timeout, Ack::Majority)` returns `Reached`, everything in that snapshot is majority-committed; if it returns `OtherHistory`, its abandoned tail never comes back. | `failover:tcBase`, `failover:tcBaseTwoWrites`, `failover:tcBaseRestart`, `failover:tcBaseLoss`, `failover:tcBaseHung`, `failover:tcBaseFails`, `failover:tcBaseWait`, `failover:tcBaseWaitThreeTerms`, `failover:tcBaseWaitRestart`, `failover:tcBaseWaitLoss`, `failover:tcBaseMembers` |
| **`wait()` visibility levels (`Ack::Caller` vs `Ack::Majority`) and `OtherHistory`.** `wait(..., Ack::Caller)` returns `Reached` once the local durable state holds the position; `wait(..., Ack::Majority)` returns `Reached` strictly once committed `snapshot()` shows it; both evaluate `OtherHistory` strictly against committed `snapshot()` (under the current design, an abandoned position whose marker starts above the current committed sequence times out rather than returning `OtherHistory` on an idle cluster until committed state advances). | not verified |
| **`catch_up()` is a linearizable read barrier and settles `Unknown` and restarts.** Once a `catch_up()` begun after an `Unknown` (or process restart) succeeds, a subsequent read on that node sees every write acknowledged anywhere before the call and is conclusive for all prior `Unknown` requests; an already-running `catch_up()` does not count, a degraded or superseded leader cannot answer it, and `wait(at, timeout, Ack::Majority)` completes a timed-out `catch_up()`. | `outcomes:tcRunningCatchUpCounts`, `outcomes:tcEarlierPositionCounts`, `outcomes:tcCatchUpWithoutSession`, `outcomes:tcCatchUpWithoutSettle`, `outcomes:tcCatchUpSettlesAll`, `outcomes:tcAskBeforeSettle`, `outcomes:tcAskAnyLeader`, `outcomes:tcPositionFirst`, `outcomes:tcCatchUpWithoutWait`, `proof-outcomes:P6_unknown`, `proof-outcomes:P6_earlier`, `proof-outcomes:mutant:catch_up_without_settle`, `proof-outcomes:mutant:health_not_checked`, `proof-outcomes:mutant:position_before_health`, `proof-outcomes:mutant:running_catch_up_counts`, `failover:tcCatchUp`, `failover:tcCatchUpRestart`, `failover:tcUnknown`, `failover:tcUnknownRestart`, `failover:tcUnknownHung`, `failover:tcAnswerUnconfirmed`, `failover:tcConfirmedEarlier`, `failover:tcConfirmAnyTerm`, `failover:tcAnswerKnownCommit`, `failover:tcAnswerCommitted`, `failover:tcAnswerPositionLast`, `failover:tcReturnsEarly`, `failover:tcNoSettle` |
| **`catch_up()` completes on an idle cluster and learns `node_number()`.** When no new writes arrive, waiting `PULL`s still deliver committed-position advances so `catch_up()` terminates; `catch_up()` also ensures this node has learned its non-zero `node_number()` from `TermRecord`. | `failover:tcCatchUpIdle`, `failover:tcCatchUpIdleLate`, `failover:tcCatchUpIdleLoss`, `failover:tcCatchUpIdleFails`, `failover:tcPullWaitsForEntries`, `failover:tcNoMarkerSnapshot`, `failover:tcNoResumeSnapshot`, `failover:tcToldOnce`, `failover:tcMovedWhileWaiting`, `failover:tcCarriesAll` (`node_number()` learning is not verified) |

### Failover and `TermRecord`

| Guarantee | Proved by |
|---|---|
| **Monotonic terms across restarts.** A node always opens in `Mode::Follower` and reads `TermRecord` before sending or answering anything, so its term never decreases across restarts; every request and reply carries the sender's term, and higher terms are adopted atomically before acting. | `failover:tcRestart`, `failover:tcStartWithoutAsking`, `failover:tcOpenAsLeader`, `failover:tcLeaderKeepsLeading`, `failover:tcReportOldTerm`, `proof-failover:clock`, `proof-failover:terms`, `proof-failover:mutant:promise_forgotten`, `proof-failover:mutant:pull_under_an_old_term`, `proof-failover:mutant:pull_of_any_term_counted` |
| **`PROMISE` adopts term before reading position; empty nodes promise nothing.** A node adopts `term` before reading its durable position and markers; a node without data promises nothing, confirms nothing, and cannot be named. | `failover:tcReportWithoutPromise`, `failover:tcEmptyNodeLeads`, `failover:tcEmptyNodeCounts`, `failover:tcPartialCopyCounts`, `proof-failover:mutant:empty_node_promises` |
| **Quorum election and log ranking.** A leader is named only on promises for the current term from a majority of `TermRecord::members`, and only if those that promised and do not rank higher than it (itself counted) form a majority; logs rank by the term of their newest registered marker in `TermRecord::markers`, then by sequence up to the next unregistered marker. | `failover:tcOnePromise`, `failover:tcAnyPromised`, `failover:tcOldReports`, `failover:tcReportShown`, `failover:tcLongestLogWins`, `failover:tcRankTermOnly`, `failover:tcMarkersOrderLeaders`, `failover:tcUnknownMarkerLowest`, `failover:tcUnknownMarkerHighest`, `failover:tcAnyUnknownCuts`, `failover:tcBlindAndExtends`, `failover:tcSickLeftOut`, `proof-failover:mutant:chosen_by_a_few`, `proof-failover:mutant:chosen_by_another_list`, `proof-failover:mutant:higher_rank_counted`, `proof-failover:mutant:longest_log_wins`, `proof-failover:mutant:any_marker_ranks`, `proof-failover:mutant:all_of_a_log_ranks`, `proof-failover:mutant:named_twice` |
| **Compare-and-swap `Register` before leading, and marker at `durable_sequence() + 1`.** A named leader drains all earlier-term in-flight plans and `ingest()`, promotes with a marker at `durable_sequence() + 1`, and registers `markers[term]` by CAS before sending any slice, taking any plan, or answering any question. | `failover:tcRegisterUnfenced`, `failover:tcRegisterTwice`, `failover:tcRecogniseAny`, `failover:tcRegisterAfterAck`, `failover:tcPlanOutlivesTerm`, `failover:tcNameHung`, `proof-failover:own`, `proof-failover:mutant:registered_in_an_old_term`, `proof-failover:mutant:registered_twice`, `proof-failover:mutant:leads_before_registered`, "set_mode(Leader) writes promotion marker at durable_sequence() + 1 across all follower entry states" |
| **Never lead after `resume()` or after restarting in the same term.** Any engine failure ends leadership: the leader steps down and calls `resume()` as a follower; a restarted leader never leads again in its registered term. | `failover:tcEngineFails`, `failover:tcResumeAndLead`, `failover:tcFailedLeaderAnswers`, `failover:tcOpenAsLeader`, `failover:tcProceedsFails`, `proof-failover:mutant:leads_after_resume` |
| **Safe `Prune` keeps `TermRecord::markers` `O(1)`.** The leader prunes entries with `t < term` (never `term` itself) by CAS only once `markers[term]` is committed on a majority of `members`. | `failover:tcCommits`, `failover:tcMarkersPruned`, `proof-failover:leader_complete`, `proof-failover:mutant:prune_before_committed`, `proof-failover:mutant:prune_own_marker` |
| **Single in-flight `TermRecord` read and `Swapped::Unknown` settlement.** A leader has one `TermRecord` call at a time and never uses an abandoned/timed-out answer; `Swapped::Unknown` retries the same swap until `Yes` or `No` (or `Node::close()`). | `failover:tcMembersSlow`, `failover:tcMembersSlowOfThree`, `failover:tcOldAnswerUsed`, `proof-failover:mutant:old_list_taken`, `proof-failover:mutant:replaced_leader_reads_on` (`Node::close()` interruption is not verified) |
| **Externalized liveness and concurrent-controller safety.** Overlapping controllers racing `Raise` and `Name` preserve safety; once failures stop and a healthy majority is up, a leader is chosen and commits. | `failover:tcProceeds`, `failover:tcProceedsAfterLoss`, `failover:tcProceedsHung`, `failover:tcProceedsFails`, `failover:tcProceedsIngestThrows`, `failover:tcProceedsFullDisk`, `failover:tcNameSick`, `failover:tcNeverNamesThem`, `proof-failover:safety` (local controller cooldowns are not verified) |
| **`TermStore` away, missing, or lower-term handling.** A leader already leading keeps serving while the store is away; a starting node answers nobody; a missing record or one with a lower term than already met is treated as a store that is away. | not verified |
| **Asynchronous `Node::handle()` and `max_pending_handles`.** `handle()` parses `request` before returning, never blocks the transport thread on long-lived RPCs, caps parked callbacks at `max_pending_handles`, and invokes `reply` exactly once. | not verified |
| **Asymmetric links and `reply_token` / `echo_token`.** Safety does not assume symmetric links; leader liveness reporting counts a follower pull as proving round-trip reachability only when `echo_token` matches the latest `reply_token` issued to that follower (reset on step-down). | not verified |

### Membership and handover

| Guarantee | Proved by |
|---|---|
| **One membership change at a time, fenced by committed marker.** The leader executes a `Change` CAS (adding or removing one non-leader member) only when a majority of the current `members` holds its own registered marker and everything up to its committed position; `committed` never decreases on a new list. | `failover:tcMembersTwoChanges`, `failover:tcMembersRemoved`, `failover:tcMembersOfTwo`, `failover:tcMembersThree`, `failover:tcMembersReplaced`, `failover:tcMembersFourTerms`, `failover:tcMembersRestart`, `failover:tcMembersLoss`, `failover:tcMembersReads`, `failover:tcMembersCatchUp`, `failover:tcChangeBeforeMarker`, `failover:tcChangeBeforeAcked`, `failover:tcCommittedGoesBack`, `failover:tcTwoAtOnce`, `failover:tcChangeUnfenced`, `failover:tcLeaderRemovesItself`, `proof-failover:versions`, `proof-failover:mutant:change_below_the_marker`, `proof-failover:mutant:change_forgets_committed`, `proof-failover:mutant:changed_by_more_than_one`, `proof-failover:mutant:changed_without_comparing`, `proof-failover:mutant:changed_in_an_old_term`, `proof-failover:mutant:committed_on_another_list` |
| **Liveness quorum on next list and removing gone nodes.** Waiting for a majority of the next list preserves progress; removing several gone members furthest-behind first lets the surviving leader continue committing down to 1 node. | `failover:tcMembersProceed`, `failover:tcMembersProceedFewer`, `failover:tcMembersGone`, `failover:tcMembersGoneOfFour`, `failover:tcWithoutNext` |
| **Joiner copy and removal cleanup.** A node being added fetches a fresh copy begun after `add_member` (pulls before or below that copy end are refused); on `remove_member`, the leader forgets the member's position and copy state only after no swap is open and a subsequent read confirms it is not in `members`. | `failover:tcMembersAdded`, `failover:tcMembersLossAgain`, `failover:tcMembersReadsJoining`, `failover:tcMembersCatchUpJoined`, `failover:tcMembersCopyFromBefore`, `failover:tcMembersEnded`, `failover:tcMembersEndedTwoTerms`, `failover:tcMembersVacuum`, `failover:tcMembersVacuumAgain`, `failover:tcTwiceMembersVacuum`, `failover:tcTwiceMembersAgain` |
| **`add_member` / `remove_member` idempotency, permanent `node_numbers`, and `NodeState::Refused`.** `add_member` allocates monotonic permanent slots `1..32,767` (reusing a previously removed id's slot, or returning `Changed::Exhausted` past `32,767`); `remove_member` retains the retired id's slot forever and throws `std::invalid_argument` for the leader itself; a removed node closes its DB (`db()` and `snapshot()` throw) and enters `NodeState::Refused` while still polling for re-addition. | not verified |
| **Graceful handover safety.** Before handing over, the leader refuses new plans with `NotApplied`, waits until every in-flight plan is answered, its whole log is committed, and `target` holds its full log; no acknowledged or in-flight write is lost and the old leader rejoins without a copy. | `failover:tcHandover`, `failover:tcHandoverOfFive`, `failover:tcHandoverSteps`, `failover:tcHandoverNotYet`, `failover:tcHandoverRestart`, `failover:tcHandoverLoss`, `failover:tcHandoverFails`, `failover:tcHandoverMembers`, `failover:tcHandoverStepsOfFive`, `failover:tcHandoverPlan`, `failover:tcHandoverProceeds`, `failover:tcHandoverEarly`, `failover:tcHandoverUncommitted`, `failover:tcHandoverTakesPlans`, `failover:tcHandoverTakenLate`, `failover:tcHandoverLeadsAgain` |
| **Controller-driven `DRAIN_FOR_HANDOVER` and `drain_ttl`.** `DRAIN_FOR_HANDOVER(term, target)` checks target membership (aborting if removed mid-drain), replies `Drained(term, drain_ttl)`, resumes accepting plans if `drain_ttl` expires without a term advance, and the controller checks margin from `t_send` before running `Raise -> PROMISE -> Name(target)`. | not verified |

### Recovery and disk or record loss

| Guarantee | Proved by |
|---|---|
| **Offline tail rewind (`DB::truncate_after`).** A forked follower rewinds only to a common prefix shared with a registered leader of its current term, never past committed `snapshot()` or `vacuum_floor()`, never dropping a committed write or exposing uncommitted entries (falling back to a full copy when rewind is refused). | `failover:tcRewind`, `failover:tcRewindReads`, `failover:tcRewindVacuum`, `failover:tcRewindVacuumPromoted`, `failover:tcRewindUnregistered`, `failover:tcRewindPastVacuum`, `failover:tcReachRewound`, "Model-based: vacuum(committed_snap) + truncate_after restores committed snapshot across serial and parallel reopen" (locking serialization against `PROMISE`/`Adopt` in C++ is not verified) |
| **Full database copy validity and crash-safe installation.** A copy keeps the live database open and serving until complete, represents one consistent leader directory, is never installed once the node leads, ingests, or resumes, survives crashes or power cuts at any point without losing both directories or failing on leftover directories, and exposes nothing newer until committed catches up. | `failover:tcCopyNames`, `failover:tcCopyOfOneDirectory`, `failover:tcCopyOfOneDirectoryRestart`, `failover:tcCopyOfTheSameLeader`, `failover:tcCopyGoesOn`, `failover:tcCopySwappedLate`, `failover:tcCopyFromOldLeader`, `failover:tcCopyKeptOnLead`, `failover:tcCopyKeptOnIngest`, `failover:tcCopyKeptOnThrow`, `failover:tcCopyWaitsForEver`, `failover:tcCopyOfTwoDirectories`, `failover:tcCopyOfTwoDirectoriesRestart`, `failover:tcRenamesUnsynced`, `failover:tcGivenUpUnsynced`, `failover:tcRemoveForkedCounts`, `failover:tcRemoveForked`, `failover:tcStopForked`, `failover:tcDirsSteps`, `failover:tcDirsSyncedAtRemoval`, `failover:tcDirsGivenUpSynced`, `failover:tcDirsSwapSynced`, `failover:tcDirsGivenUpLate`, `failover:tcDirsGivenUpInPlace`, `failover:tcDirsRestartGivesUp`, `failover:tcDirsReplacedSecond`, `failover:tcDirsFetchedSecond`, `failover:tcDirsRenamedUnsynced`, `failover:tcDirsRemovedUnsynced`, `failover:tcDirsOpenRemoves`, `failover:tcDirsEmptiedAlone`, `failover:tcDirsWithoutStoreIgnores`, `failover:tcDirsWithoutStoreSwaps`, `failover:tcDirsOldNotCleared`, `proof-failover:copies`, `proof-failover:swaps`, `proof-failover:mutant:copy_from_another_term`, `proof-failover:mutant:copy_over_an_ingest`, `proof-failover:mutant:copy_kept_when_ingest_throws` |
| **Failed copy abandonment halts lead, ingest, and resume.** If abandoning a completed copy fails to persist, the node enters `Degraded` / steps down rather than leading, ingesting, or resuming, so a later restart cannot replace newer history with the abandoned copy. | not verified |
| **Leased copy sessions without pausing vacuum.** Leader copy sessions are bounded by `max_concurrent_copies`, never pause `Node::vacuum()`, and release pinned files automatically after `copy_lease_timeout` if a copying follower stops responding. | not verified |
| **Atomic position and marker read across directory swap.** Reading `(term, durable_sequence(), marker)` for `PULL` or `PROMISE` never mixes a position from before a directory swap/rewind with a marker or term from after it. | not verified |
| **Lost-record recovery (stopped cluster).** With every node and controller stopped and pending `.copy-ready` swaps completed, choosing the longest log of the majority agreeing furthest on the odd-sized list of the last two lists preserves every acknowledged commit (and retries with another node of that majority if the chosen one cannot start). | `failover:tcAgain`, `failover:tcAgainForked`, `failover:tcAgainRestart`, `failover:tcAgainFails`, `failover:tcAgainReads`, `failover:tcAgainNext`, `failover:tcAgainNextTail`, `failover:tcDisksLost`, `failover:tcProceedsDisksLost`, `failover:tcUnknownRecordLost`, `failover:tcMembersLostRecord`, `failover:tcMembersLostTail`, `failover:tcMembersLostTailOfThree`, `failover:tcMembersTold`, `failover:tcMembersToldTail`, `failover:tcMembersAgain`, `failover:tcMembersAgainOther`, `failover:tcMembersAgainOtherOfThree`, `failover:tcLostLongest`, `failover:tcLostShowsAbsent`, `failover:tcLostAnyMajority`, `failover:tcLostPastMarker`, `failover:tcLostWithoutOne`, `failover:tcLostShorter`, `failover:tcLostRunning`, `failover:tcLostNextHighest`, `failover:tcLostByList`, `failover:tcLostChooserRuns`, `failover:tcLostCopyLeft`, `failover:tcLostEmptiedAtOnce`, `failover:tcLostBehind`, `failover:tcLostLastList`, `failover:tcLostListBefore`, `failover:tcLostOlderList`, `failover:tcDoneAtOnce`, `failover:tcLostRemovedIgnored`, `failover:tcLostChosenLeftOut`, `failover:tcDisksLostRunning`, `failover:tcDisksLostCopyMissed` |
| **Lost-record recovery with controller running, old logs, or pruned markers under majority disk loss.** Stopping controllers before recreating `TermRecord`, passing `first_node_number` strictly above any prior `next_node_number`, and choosing the best surviving log when `TermRecord::markers` was pruned and a majority of disks was lost. | not verified |

### Vacuum

| Guarantee | Proved by |
|---|---|
| **Cluster retention bound (`retain_after`).** The leader lowers `retain_after` to the lowest position reported by other members in the current term (0 for unreported members, and tracking any joiner from 0 -> copy end -> accepted pulls); followers use the highest bound received from any leader since start (reset to 0 on rewind or swap), so no member resumes below what was vacuumed. | `failover:tcVacuum`, `failover:tcVacuumRestart`, `failover:tcVacuumAndLoss`, `failover:tcBoundIdle`, `failover:tcFiveVacuum`, `failover:tcMembersVacuum`, `failover:tcMembersVacuumRestart`, `failover:tcMembersVacuumAgain`, `failover:tcMembersBoundIdle`, `failover:tcTwiceVacuum`, `failover:tcTwiceVacuumLoss`, `failover:tcRetainMajority`, `failover:tcRetainHeard`, `failover:tcRetainUnbounded`, `failover:tcBoundKept`, `failover:tcReportsKept`, `failover:tcBoundUntold` |
| **Committed-snapshot retention and durable `vacuum_floor()`.** `Node::vacuum` skips compaction until a committed `snapshot()` exists, never drops entries live in `snapshot()` or above `snapshot().sequence()`, and durably raises `vacuum_floor()` so later `DB::truncate_after` cannot lose superseded values. | `failover:tcRewindVacuum`, `failover:tcRewindVacuumPromoted`, `failover:tcRewindPastVacuum`, `failover:tcVacuumUnclamped`, "vacuum with committed_snap clamps effective_retain_after to committed_snap.sequence() and validates committed_snap", "Model-based: vacuum(committed_snap) + truncate_after restores committed snapshot across serial and parallel reopen" |
| **No 5+ node committed-snapshot gap.** A follower that has ingested the committed position immediately exposes it through `snapshot()` (`here = true`, `wait()` unblocks), even when multiple uncommitted writes arrived in one slice and quorum landed on an earlier one. | `failover:tcFiveSnapshotGap`, `failover:tcNoUnitBoundarySnapshots`, "ingest boundary_snaps captures durable commit-unit snapshots across batches, overwrites, rotations and backends" |

### `Node::open` and options

| Guarantee | Proved by |
|---|---|
| **`Node::initialize` and `Node::make_record` validation and idempotency.** `initialize` refuses a directory with existing data files; `make_record` validates `1 <= members.size() <= 32767`, no duplicates, `leader` in `members`, and `first_node_number` in range without overflowing `32,767`, and is idempotent if an identical record already exists. | not verified |
| **`Node::open` option and directory validation.** `Node::open` returns immediately without waiting for peers, refuses invalid `NodeOptions` (`max_session_outcomes < 1`, `max_uncommitted_writes < 1`, `max_uncommitted_bytes < max_plan_bytes`, `max_pending_handles < 1`, `engine.fail_recovery_on_crc_errors = false`), refuses a mount-root `<dir>`, and never creates an empty leader database automatically. | not verified |
| **`Node::close()` lifecycle and thread safety.** Public `Node` methods are thread-safe; `close()` cancels and completes all parked `handle()` callbacks, interrupts pending `TermStore` swap retries, stops background loops, and closes the engine; `~Node()` calls `close()` (`noexcept`). | not verified |
| **No package keys and no local sidecar state.** `bytecaskdb-cluster` writes no keys of its own into the engine and persists no state outside the engine's data files (with `TermStore` external). | not verified |
| **Size-limit monotonicity and protocol version compatibility.** A leader refuses followers with lower size limits or incompatible protocol versions; each release speaks its own version and the previous one. | not verified |
| **Kubernetes StatefulSet startup and rolling upgrades.** StatefulSet pods start cleanly against a Kubernetes `TermStore`, `/health` reflects `Node::status()`, `livenessProbe` never depends on leader reachability, and `OnDelete` upgrades followers -> handover -> old leader with zero forks. | not verified |

---

## SQL layer on a cluster guarantees

### `synchronous_commit`

| Guarantee | Proved by |
|---|---|
| **`bytecask.synchronous_commit = 'local'` (default) vs `'on'`.** `'local'` commits DML with `Ack::Caller` and pins DML reads from `db()->snapshot()`; `'on'` (or `'majority'`) commits with `Ack::Majority` and pins reads from `node.snapshot()`. DDL always commits with `Ack::Majority` and reads/publishes `LiveCatalog` against `node.snapshot()`. | not verified |
| **Switching `synchronous_commit` within a session.** Changing `bytecask.synchronous_commit` between `'local'` and `'on'` preserves visibility guarantees (`'on'` reads never expose uncommitted writes; DDL committed in `'local'` carries `Ack::Majority` on `here = false` so subsequent `Parse`/DML waits for `node.snapshot()`). | not verified |
| **`Database::open` on a cluster refuses `SyncMode::NoSync` and `AtInterval`.** Only `AtEveryCommit` is accepted on a cluster `Node`; `Database` does not close the underlying engine or run an `AtInterval` flusher. | not verified |

### Connection visibility and orphaned commits

| Guarantee | Proved by |
|---|---|
| **Node-wide `catch_up()` after `Unknown` (08007) or node start.** No statement or transaction takes a new snapshot on any connection until a `catch_up()` begun after the `Unknown` or restart has succeeded; the first waiter calls it and others share it. | `sql:tcConnReference`, `sql:tcConnThree`, `sql:tcConnReplaced`, `sql:tcConnLeads`, `sql:tcConnNodeForgets`, `sql:tcConnNothingAfterUnknown`, `sql:tcConnOnlyItsOwn`, `sql:tcConnGoneUnknown`, `sql:tcConnLeaderReadsOn`, `sql:tcConnJoinsCatchUp`, `sql:tcConnRunsAfterFailedCatchUp`, `sql:tcConnRetriesUnknown`, `sql:tcConnCatchUpSettlesNothing`, `sql:tcConnCatchUpDoesNotWait`, `sql:tcConnAsksDegraded` |
| **Kept `catch_up()` position across timeouts, cancels, and `OtherHistory`.** If `catch_up()` times out or is cancelled after the leader answered, the node keeps `at` so subsequent calls wait on it instead of asking again forever; a later `Unknown` or restart discards it, and `OtherHistory` asks the leader again. | `sql:tcConnFarBehind`, `sql:tcConnFarBehindStart`, `sql:tcConnRunsOn`, `sql:tcConnCancelKeepsAsked`, `sql:tcConnAsksAgain`, `sql:tcConnCancelDropsAsked`, `sql:tcConnKeptForLaterUnknown`, `sql:tcConnAskedOutlives`, `sql:tcConnAskedOtherIsLimit` |
| **Per-connection position on `here = false`; write-nothing commits leave nothing.** A `Committed` or refused reply with `here = false` leaves its `(Position, Ack)` watermark on that connection so its next `Parse`/`Bind`/`Describe`/`prepare` or snapshot waits for it; a write-nothing commit (`SELECT … FOR UPDATE` alone) leaves no watermark. | `sql:tcConnUpdate`, `sql:tcConnUpdateReplaced`, `sql:tcConnLock`, `sql:tcConnLockReplaced`, `sql:tcConnParseDoesNotWait`, `sql:tcConnForgetsNotHere`, `sql:tcConnRefusalLeavesNothing`, `sql:tcConnNotHereIsError`, `sql:tcConnLockLeaves`, `sql:tcConnLockLeavesLost` (per-watermark `Ack` tagging is not verified) |
| **New connections wait only on orphaned commits, never healthy live commits.** A new connection's first snapshot waits only for statements already orphaned before it arrived and the highest unreached `(Position, Ack)` watermarks left by disconnected `Committed` (`here = false`) writers (scoped to the node process); healthy live statements (such as a retrying `CREATE INDEX`) never stall new logins. | `sql:tcConnBackRestart`, `sql:tcConnBackThrow`, `sql:tcConnBackReplaced`, `sql:tcConnBackLeads`, `sql:tcConnBackOther`, `sql:tcConnBackOtherTwice`, `sql:tcConnBackPool`, `sql:tcConnBackLock`, `sql:tcConnBackTwice`, `sql:tcConnNewDoesNotWait`, `sql:tcConnNewNotForRetry`, `sql:tcConnNewAsksBetween`, `sql:tcConnNewPositionFirst`, `sql:tcConnNewWaitsForHealthy`, `sql:tcConnNewWaitsForLater`, `sql:tcConnNewFollowsKept`, `sql:tcConnKeepsNothing`, `sql:tcConnKeepsNotTheGone`, `sql:tcConnKeepsLock`, `sql:tcConnKeptOutlives` (dual majority/caller watermarks are not verified) |
| **Bounded, interruptible waits and `OtherHistory` handling.** Pre-snapshot waits are bounded by `DatabaseOptions` timeout and ended by statement deadline, cancel request, `close()`, or server stop (refusing with class 57). `OtherHistory` on a refusal drops the position and continues; on an abandoned committed position it drops the position and refuses that one call with class 57. | `sql:tcConnEmbedded`, `sql:tcConnEmbeddedNotCounted`, `sql:tcConnEndsLeaderAway`, `sql:tcConnEndsPool`, `sql:tcConnEndsDegraded`, `sql:tcConnEndsUpdate`, `sql:tcConnEndsByCancel`, `sql:tcConnEndsByClose`, `sql:tcConnEndsByStop`, `sql:tcConnNoLimit`, `sql:tcConnCancelDoesNotEndWaits`, `sql:tcConnCloseDoesNotEndWaits`, `sql:tcConnStopDoesNotEndWaits`, `sql:tcConnCatchUpForPosition`, `sql:tcConnLostIsReached`, `sql:tcConnLostIsNoLeader`, `sql:tcConnRefusalSaidLost`, `sql:tcConnWaitIgnoresMarker` |
| **Server waits hold no worker thread.** A session waiting before a snapshot yields its worker thread and is re-queued when the wait completes, so waiting sessions never starve sessions that already hold a snapshot. | not verified |

### `LiveCatalog`

| Guarantee | Proved by |
|---|---|
| **Non-blocking committed-snapshot catalog publication and fresh binding.** Every statement binds against a catalog at least as new as the committed snapshot when it starts, never runs a plan bound at a different version than its snapshot's, never waits on an in-flight DDL when reading from a committed snapshot (`synchronous_commit = 'on'`), never regresses the published catalog to an older version (and publishes a local DDL only once `node.snapshot()` shows it), and never rejects a DDL solely because two loads produced distinct catalog objects of the same version. | `sql:tcCatReference`, `sql:tcCatTwoOthers`, `sql:tcCatTwoDdls`, `sql:tcCatAlone`, `sql:tcCatAloneLarger`, `sql:tcCatLarger`, `sql:tcCatPinWaits`, `sql:tcCatBindPublished`, `sql:tcCatCompareObjects`, `sql:tcCatCheckThenStore`, `sql:tcCatPublishNotHere`, `sql:tcCatPublishUnknown`, `sql:tcCatPinStoresAny`, `sql:tcCatCommitStoresAny`, `sql:tcCatPinKeepsPublished`, `sql:tcCatPinTrustsPublished`, `sql:tcCatRunsOldPlan` |
| **`'local'` DML waits on an active in-flight DDL instead of running with a stale catalog.** Under the default `synchronous_commit = 'local'`, a DML statement never runs against a local `db()->snapshot()` containing an uncommitted DDL using an older catalog; while a newer DDL is in flight locally, it waits until `node.snapshot()` catches up (or refuses with class 57 on timeout). | not verified |

### Hidden row ids

| Guarantee | Proved by |
|---|---|
| **Disjoint, never-reused per-node ranges and collision-free seeding.** Each node allocates hidden row ids in its permanent `1..32,767` range from `Node::node_number()` (never reusing a removed node's range), stops at the end of its range, seeds past its prior writes and any older open transaction snapshot, and never collides (`23505` or `40001`) across concurrent nodes, deleted rows, restarts, or failovers. | `sql:tcIdReference`, `sql:tcIdTwoNodes`, `sql:tcIdTwoDeleted`, `sql:tcIdReplaced`, `sql:tcIdReplacedTwoNodes`, `sql:tcIdRangeEnds`, `sql:tcIdLarger`, `sql:tcIdSnapshotFirst`, `sql:tcIdSeedLatestOnly`, `sql:tcIdScansOnce`, `sql:tcIdSeedWholeTable`, `sql:tcIdNumberMoved`, `sql:tcIdSeedAtOpen`, `sql:tcIdSeedAtOpenReplaced`, `sql:tcIdCatchUpDoesNotWait`, `sql:tcIdSharedRange`, `sql:tcIdReseeds`, `sql:tcIdCountsPastRange`, `sql:tcIdOldSessionLives`, `sql:tcIdSameNumber`, `sql:tcIdSameNumberNoCheck` |
| **Refuse keyless `INSERT` when `Node::node_number() == 0`.** An `INSERT` into a table without a primary key refuses with a class 57 error if `Node::node_number()` is `0`, never falling back to reserved range `0`. | not verified |

### Isolation and SQLSTATEs

| Guarantee | Proved by |
|---|---|
| **Snapshot isolation on every node; `SERIALIZABLE` refused (`0A000`).** Every node in a cluster provides snapshot isolation (with `SELECT … FOR UPDATE` preventing write skew on read rows) and refuses `SERIALIZABLE` with SQLSTATE `0A000` everywhere, leader included. | not verified |
| **Outcome-to-SQLSTATE mapping and local refusal classification.** `Conflict`/`TooOld` retries in autocommit or reports `40001`/`23505` (classified from the local copy once `at` is shown, else `40001`), `NotApplied` reports class 57, `Unknown` reports `08007`, wait timeouts report class 57, autocommit DDL conflicts report `40001`, and backfills exceeding the plan size limit report `54000`. | not verified |
| **Commit timeout independent of statement deadline.** A statement timeout does not cancel an in-flight commit into `08007`; commit waits use a dedicated `DatabaseOptions` timeout. | not verified |

---

## Model and proof assumptions

Every assumption built into the five P models and PVerifier proofs, mapped to
the contract row, test, or script that backs it (or `not verified` where a gap
remains).

| Assumption | Model/Proof | Backed by |
|---|---|---|
| One running process per node id (a restart ends the old process before the new one starts). | `proof-outcomes`, `proof-failover`, `outcomes` | `bytecaskdb-cluster/CONTRACT.md` (*Conditions*), `outcomes:tcOneIdNeedlessUnknown`, `outcomes:tcOneIdSafe` |
| A plan is sent at most once and `Transport` delivers each message at most once, with replies matched to their exact request. | `proof-outcomes`, `outcomes` | `bytecaskdb-cluster/CONTRACT.md` (*Conditions*), `outcomes:tcTransportDeliversTwice`, `failover:tcTwiceCommits` |
| Each handler step (`apply_batch`, taking position, waiting, or a mutex-protected state transition) is atomic and uninterrupted. | `proof-outcomes`, `proof-failover` | not verified (code-level mutex/sans-I/O discipline; checked once `Node` is implemented) |
| Single leader and single log (no leader replacement or history fork). | `proof-outcomes`, `outcomes` | `failover:tcCommits`, `failover:tcUnknown`, `proof-failover:safety` |
| `apply_batch` reports a conflict only against a published write (never an unpublished in-flight write). | `outcomes` | `CONTRACT.md` (*`apply_batch`*), "pipeline: a plan that loses to a write not yet published reports the conflict once a retry can see that write" |
| One `TermStore` with linearizable reads and conditional compare-and-swap writes; never restored from backup. | `proof-failover`, `failover` | `bytecaskdb-cluster/CONTRACT.md` (*Conditions*), `failover:tcRecordRestored` |
| No two nodes draw the same `ChangeMarker` id, and a node never reuses one (random 64-bit id collision assumed negligible). | `proof-failover`, `failover` | `CONTRACT.md` (*`set_mode` / `mode`*) |
| Any two majorities of one member list, or of two lists differing by one node, share a node (`majorities_meet`). | `proof-failover` | `proof-failover:quorums` (arithmetic fact on finite sets; `refuse_false` checks consistency) |
| A `ChangeMarker` uniquely identifies a finite log prefix (same marker at a sequence means identical entries up to it; `history_*` axioms). | `proof-failover`, `failover` | `CONTRACT.md` (*`ingest`*), `CONTRACT.md` (*`set_mode` / `mode`*) |
| Predicate axioms (`fits`, `joined`, `ranks`, `voted`, `held`, `loses`, `pruned_registry`) and init-conditions do not contradict each other (`false` is refused at base case). | `proof-failover`, `proof-outcomes` | `bytecaskdb-cluster/model-check/run.py` (`refuse_false`, `unsound_uses`) |
| Cluster starts as in *Starting a cluster*: term 1, initial leader, no registered marker, every node with leader's log or empty. | `proof-failover`, `failover` | `failover:tcStart`, `failover:tcStartCrash`, `failover:tcStartReads`, `failover:tcStartProceeds` (`Node::initialize`/`make_record` C++ validation is not verified) |
| Local storage keeps synced writes/renames or loses the whole disk; `fdatasync` never lies. | `proof-failover`, `failover` | `CONTRACT.md` (*Conditions*) |
| Restart reads `TermRecord` and adopts its term atomically before sending or answering anything. | `proof-failover`, `failover` | `bytecaskdb-cluster/CONTRACT.md` (*Failover and `TermRecord`*), `failover:tcStartWithoutAsking` |
| Engine durability and recovery: promotion marker at `durable_sequence() + 1` is durable before mode changes; `ingest()` is atomic and durable before visible; `resume()` keeps complete units that reached the file and starts a new history on next leader write; vacuum keeps all `ChangeMarker`s. | `proof-failover`, `failover` | `CONTRACT.md` (*`set_mode` / `mode`*), `CONTRACT.md` (*`ingest`*), `CONTRACT.md` (*`resume`*), `CONTRACT.md` (*`vacuum`*) |
| Offline tail rewind (`DB::truncate_after`) restores an exact commit-unit prefix `>= vacuum_floor()` without corrupting superseded values when `DB::vacuum(committed_snap)` clamped `retain_after`. | `failover` | `CONTRACT.md` (*`truncate_after`*), `CONTRACT.md` (*`vacuum`*), `failover:tcRewind`, `failover:tcRewindVacuum` |
| Small-instance bounds (3 nodes for most `failover` rows, 4 for membership, 5 for `FiveNodes`/handover; bounded fault counts per check). | `failover`, `outcomes`, `sql` | `proof-failover:safety`, `proof-outcomes:safety` (unbounded proofs cover core failover and outcomes safety; bounded-only properties such as vacuum, `Dirs.p`, rewind, and SQL remain small-instance checked) |
| `World.p`'s `HandoverSteps()` models leader-driven `hand_over()` rather than external controller-driven `DRAIN_FOR_HANDOVER` + `drain_ttl`. | `failover` | not verified |
| `World.p`'s `BestToName()` (`tcProceeds*`) approximates local controller cooldowns with deterministic term-modulo rotation (`turn[recTerm % sizeof(turn)]`) when every eligible candidate reports it cannot lead. | `failover` | not verified (cooldown-specific controller behavior is not modeled) |
| `Dirs.p` models a power cut as rolling the parent directory back to some rename since the last `fsync(parent)`, and directory removal in two steps (partial files then entry). | `failover` | `failover:tcDirsSteps` (real filesystem crash testing on ext4/XFS/FUSE is not verified) |
| Lost-record recovery assumes all nodes and controllers are stopped and the operator inspects completed `.copy-ready` swaps and follows the odd-list rule without concurrent controllers. | `failover` | `failover:tcLostRunning`, `failover:tcLostChooserRuns`, `failover:tcLostCopyLeft` (lost-record with running controller / pruned markers under majority disk loss is not verified) |
| Pre-snapshot SQL waits can always time out unless disabled (`noLimit`), and do not hold a server worker thread. | `sql` | `sql:tcConnEndsLeaderAway`, `sql:tcConnNoLimit` (worker-pool non-blocking yield is not verified) |
| Unmodeled SQL cluster concerns: DDL backfill size limit (`54000`), rolling-upgrade schema compatibility across two releases, local `23505` vs `40001` classification, `SERIALIZABLE` (`0A000`) refusal, `synchronous_commit` `'local'` vs `'on'`, and multiple automatic failovers. | `sql` | not verified |

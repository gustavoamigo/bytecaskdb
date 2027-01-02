# Models of the cluster design

The rules of two design documents, written as programs in
[P](https://p-org.github.io/P/) and checked before there is any code:

- `bytecaskdb-cluster/docs/cluster_design.md`
- `bytecaskdb-sql-layer/docs/cluster_design.md`

They check the text, not an implementation. When the text changes, change the model
with it: its comments quote the sentences it follows.

## What each directory models

| Directory | What it is about | Evidence |
|---|---|---|
| `outcomes` | What `commit()` and `catch_up()` answer when messages are lost or late, processes restart, and the leader evicts from its bounded per-session cache | small instances, every order |
| `proof-outcomes` | Of the same: the outcomes of `commit()` are true, no plan is applied twice, bounded cache eviction with `min_accepted` is safe, and the position of a `catch_up()` is conclusive. For one leader that is not replaced | proof, any size |
| `failover` | Automatic failover: terms, naming a leader, marker pruning, 5-node commit-unit boundary snapshots, reads, offline tail rewind (`DB::truncate_after`), copies and 3-name POSIX directory swaps, adding and removing members, handing over, lost disks, and a lost record | small instances, every order |
| `proof-failover` | Every later leader has every commit that a leader knew to be committed, across arbitrary concurrent controllers raising terms, membership changes, and pruning of markers `< term` once committed on a majority | proof, any size |
| `sql` | What a SQL connection sees (including new connections waiting only on orphaned commits), sessions that change `synchronous_commit`, the published catalog, and hidden row ids | small instances, every order |

The properties, what is assumed and what is not modelled are in the first comment of
`checks.txt` for `failover`, and of `Proof.p` for the proofs. For `outcomes` they are in
`PSrc/Cluster.p`, at its head and its end. For `sql` they are at the head of each file
in `PSrc/`, and `checks.txt` adds what is not modelled.

## What each kind of evidence says

- **A proof** (PVerifier, P's proof tool) holds for any number of nodes, requests,
  restarts and terms. It is by induction: each step keeps a set of invariants, and the
  promises follow from them. It says nothing about whether anything ever finishes.
- **"correct for any depth"** (PEx, P's exhaustive checker; `pex` in the third column of
  `checks.txt`) means that every order of the steps was tried, for the sizes that this
  row sets and from the state where it starts: three nodes most often, a few commits and a
  few failures. Some rows start after a fixed series of steps. Two vacuum rules and the
  uncommitted slice-boundary snapshot rule need five nodes before a check fails without
  them; `failover/PTst/FiveNodes.p` has them.
- **Sampled** (`check` in the third column of `checks.txt`) means that thousands of
  random orders were tried. That finds mistakes and proves nothing.

A row that expects `ok` could also pass because the model is too weak to fail. Two kinds
of rows guard against that:

- **A rule taken out.** The row must then fail, with the property it names. In the proofs
  the same is done with the patches in `mutants/`: the invariant that a patch names must
  no longer be proven. That shows that the proof needs the rule.
- **A situation denied.** Rows that expect `bug:reach`, `bug:REACH`, `bug:happened` or
  `bug:R` and a number claim that something never happens, and must fail. They show that
  the model gets there.

## The rules, and what fails without each

These are the ones that matter most. `checks.txt` has every rule that is modelled.
"proof" marks a patch in the `mutants/` directory of the proof.

### Commit outcomes and bounded session cache: `outcomes` and `proof-outcomes`

`OPEN` starts a node's session with the leader. `SETTLE` asks the leader what became of a
request.

| Rule | Where in the text | Where in the model | Fails without it | What goes wrong then |
|---|---|---|---|---|
| A plan is never sent again; the node asks what became of it | *Commit outcomes and lost replies* | `Cluster.p` LoseCall | `tcPlanSentAgain` | The write is applied twice when only the reply was lost. |
| SETTLE for a request that never arrived makes the leader refuse it later | *Sessions and settling lost replies* | `Cluster.p` LeaderSettles | `tcSettleForgets`; proof: `settle_not_recorded` | NotApplied is reported, then the late plan arrives and is applied. |
| Evicting an entry from the bounded session cache advances `min_accepted` past it and refuses late plans `< min_accepted` | *Sessions and settling lost replies* | `Cluster.p` EvictThrough, PlanArrives | `tcEvictForgetsNumber`, `tcLowerNumberTaken`; proof: `evict_forgets_number`, `lower_number_not_refused` | A late plan already settled as NotApplied and evicted is applied. |
| SETTLE for a running request waits for it, even below `min_accepted` | *Sessions and settling lost replies* | `Cluster.p` LeaderSettles | `tcEvictedBeforeRunning`; proof: `settle_below_not_waited` | `catch_up()` goes on, a read shows no write, and the write is applied afterwards. |
| An OPEN names the session it replaces | *Sessions and settling lost replies* | `Cluster.p` OpenArrives | `tcOpenNamesNothing`; proof: `late_open_ends_session` | A late OPEN ends the session in use, and a commit is Unknown though the leader knows its outcome. |
| An OPEN is answered once the earlier sessions' running requests have ended | *Sessions and settling lost replies* | `Cluster.p` OpenArrives, AnswerOpen | `tcOpenAnswersAtOnce`; proof: `open_answered_early` | After a restart of the node a read shows no write, and the old process's commit is applied later. |
| A SETTLE in a session the leader does not know is Unknown | *Sessions and settling lost replies* | `Cluster.p` LeaderSettles | `tcUnknownSessionSaysNotApplied`; proof: `unknown_session_not_applied` | A restarted leader reports NotApplied for a write that is in its log. |
| `catch_up()` settles every Unknown request before it asks for the position | *Settling `Unknown` with `wait()` and `catch_up()`* | `Cluster.p` NextQuestion | `tcAskBeforeSettle`, `tcCatchUpWithoutSettle`; proof: `catch_up_without_settle` | The plan arrives after the position was taken: absent in the read, present later. |
| The leader checks that it is healthy first, and takes its position after | *Settling `Unknown` with `wait()` and `catch_up()`* | `Cluster.p` LeaderLooks, AskEnds | `tcPositionFirst`; proof: `position_before_health` | A `resume()` in between brings back a write that the position does not have. |
| Only a `catch_up()` called after the Unknown counts, also when `wait()` completes it | *Settling `Unknown` with `wait()` and `catch_up()`* | `Cluster.p` StartCatchUp, Succeed | `tcRunningCatchUpCounts`, `tcEarlierPositionCounts`; proof: `running_catch_up_counts` | A position from before the write passes for a conclusive one, and the write appears later. |

### Automatic failover: `failover` and `proof-failover`

| Rule | Where in the text | Where in the model | Fails without it | What goes wrong then |
|---|---|---|---|---|
| A node adopts the term first, and only then reads its position | *Choosing a leader and externalized liveness* | `World.p` PromiseTerm | `tcReportWithoutPromise` | The node still acknowledges a write to the old leader after its report, and the next leader lacks that commit. |
| A node without data promises nothing | *What a node keeps in memory* | `proof-failover/System.p` Node, ePromise | proof: `empty_node_promises` | A node that lost its disk completes a majority that knows nothing of the writes it had acknowledged. |
| A node never goes back on a promise, not even over a restart | *What a node keeps in memory* | `proof-failover/System.p` Node, eRestart | proof: `promise_forgotten` | It acknowledges to the old leader after the new one was chosen, and a commit is lost. |
| A leader is named only on promises from a majority | *Choosing a leader and externalized liveness* | `World.p` CanWin | `tcOnePromise`; proof: `chosen_by_a_few` | The other two nodes had the commit, and a node without it leads. |
| Those that promised and do not rank higher than it are a majority of the members | *Choosing a leader and externalized liveness* | `World.p` CanWin | `tcAnyPromised`; proof: `higher_rank_counted` | One that lacks a commit is named, though most of the members rank higher. |
| Logs rank by the term of their last registered marker, then by sequence | *Which log is the best* | `World.p` Rank | `tcLongestLogWins`; proof: `longest_log_wins`, `any_marker_ranks` | An old leader with a long tail that nobody else has beats the log with the commit. |
| Registering a marker is a compare-and-swap | *The term record* | `World.p` Register | `tcRegisterUnfenced`; proof: `registered_in_an_old_term`, `registered_twice` | A replaced leader registers its marker, and the next controller trusts a history that nobody followed. |
| Markers `< term` are pruned, all or some, only after `markers[term]` is committed on a majority (never pruning `term` itself) | *The term record* | `World.p` PruneMarkers; `proof-failover/System.p` ePrune | `tcMarkersPruned`; proof: `prune_before_committed`, `prune_own_marker` | Old markers are dropped before a majority outranks them, letting a stale log win. |
| A leader has one call to the record at a time, and does not use the answer of one that it gave up | *The term record* | `World.p` UseList | `tcOldAnswerUsed`, `tcOldListForEver`; proof: `old_list_taken` | It is two changes of the members behind, and its majority has no node in common with the next leader's. |
| A leader never writes after `resume()`: it steps down | *Becoming the leader* | `World.p` WriteThrows and Resume | `tcResumeAndLead` | Its next commits follow a marker of no term, rank for nothing, and are lost. |
| Every plan of an earlier term has ended before a node is promoted | *Becoming the leader* | `World.p` MayPromote | `tcPlanOutlivesTerm`, `tcNameHung` | A write that hung is made after a read has shown that it never was. |
| A commit counts once a majority holds it and the leader's own marker | *When a commit counts* | `World.p` Committed | `tcAckAlone`, `tcAckBeforeOwnMarker`; proof: `acknowledged_by_a_few`, `commit_below_the_marker` | An entry is acknowledged without a safe majority and lost on failover. |
| `ingest()` captures a persistent-tree snapshot at every commit-unit boundary `>= max(m.committed, leader_marker_seq)` (plus end-of-slice) within one synced slice | *Following in a term* | `World.p` Ingest, SnapshotAt; `FiveNodes.p` | `tcNoUnitBoundarySnapshots` | On 5+ nodes, a follower that pulled `[w1, w2]` in one bulk slice has no snapshot at `committed` (`w1`) and stays stuck below it. |
| After a restart a node shows nothing until everything it recovered is committed | *What a read shows* | `World.p` Open | `tcReadAllAfterRestart` | Readers see a recovered write that is lost with the next leader. |
| A copy shows nothing newer until the committed position has reached it | *A node on an abandoned history* | `World.p` PutInPlace | `tcShownAtOnce` | The node swaps in a copy with an uncommitted write and shows it; the next leader lacks it. |
| `catch_up()` confirms the term on a majority after settling and taking end of log | *Settling `Unknown` with `wait()` and `catch_up()`* | `World.p` Answer, QuestionArrives | `tcAnswerUnconfirmed`, `tcNoSettle`, `tcAnswerKnownCommit`, `tcAnswerCommitted`, `tcAnswerPositionLast` | A replaced leader answers or misses an inherited/uncommitted write. |
| A forked follower rewinds via `DB::truncate_after` only to the common prefix with a registered leader of its current term, never past `max_vacuum_floor`, and vacuum clamps `effective_retain_after = min(retain_after, committed_snap.sequence())` | *A node on an abandoned history*, *Vacuum under failover* | `World.p` CanRewind, Rewind, CanVacuum, Vacuum | `tcRewindUnregistered`, `tcRewindPastVacuum`, `tcVacuumUnclamped` | Rewinding against a stale leader drops an acknowledged commit, or unclamped/unchecked vacuum loses superseded values on rewind. |
| A copy is given up before the node leads or ingests, is of one directory, clears leftover `.copy-old`, and uses two synced POSIX renames (`.copy-staging` -> `.copy-ready` -> live / `.copy-old`) | *A node on an abandoned history* | `World.p` GiveUpCopy, CopiesFrom, PutInPlace; `Dirs.p` | `tcCopyKeptOnLead`, `tcCopyKeptOnIngest`, `tcCopyKeptOnThrow`, `tcCopyOfTwoDirectories`, `tcDirsOldNotCleared`, `tcDirsSyncedAtRemoval`; proof: `copy_over_an_ingest`, `copy_kept_when_ingest_throws` | An old copy overwrites a newer commit, hits `ENOTEMPTY`, or mixes two histories. |
| A node reports the position, the marker there and its marker list from one directory at one moment | *Following in a term* | `World.p` MyPull, MyPromise | `tcPullAcrossSwap`, `tcPromiseAcrossSwap`, `tcPromiseAcrossRewind` | A node swaps in a shorter copy, or rewinds, while it reports. It is counted for a commit it does not have, or named leader without it. |
| Vacuum bound resets to 0 after swap; leader uses only reports of this term | *Vacuum under failover* | `World.p` PutInPlace, StepDown, RetainAfter | `tcBoundKept`, `tcReportsKept` | On five nodes, a node vacuums past a slower member, which silently misses a delete. |
| Membership changes one at a time by CAS after a majority holds the leader's marker and committed position | *Adding and removing members* | `World.p` MayChange, ChangeList, HoldsNext | `tcChangeBeforeMarker`, `tcChangeBeforeAcked`, `tcCommittedGoesBack`, `tcTwoAtOnce`, `tcChangeUnfenced`, `tcLeaderRemovesItself`, `tcWithoutNext`; proof: `change_below_the_marker`, `change_forgets_committed`, `changed_by_more_than_one`, `changed_without_comparing`, `changed_in_an_old_term` | Two lists have disjoint majorities, losing a commit or wedging the cluster. |
| `wait()` for a position whose marker is above all that the node shows asks the leader, as a `catch_up()` begun after the call | *What a read shows* | `World.p` WaitAsked, WaitIdle | `tcWaitNeverAsks`, `tcWaitOnRunningAsk` | On an idle cluster `wait()` never ends for a position that a failover abandoned; with an older answer, a live commit is called abandoned. |
| `wait()` compares markers with the committed snapshot only, at both `Ack` levels | *What a read shows* | `World.p` IsAbandoned | `tcWaitOtherOnHeld`, `tcWaitOnlyAtEnd` | A node that has forked calls a live commit abandoned. Without the early answer, `wait()` never ends where the new history is shorter. |
| `commit()` with `Ack::Caller` answers `here = true` only while the node is in the term whose leader wrote the write | *Commit outcomes and lost replies* | `World.p` CallerSteps | `tcCallerAnyTerm` | A slice lands after the caller promised a new term, and a commit on two of three nodes is lost. |
| The controller waits up to `promise_wait` for every member, and names the highest-ranked log | *Choosing a leader and externalized liveness* | `World.p` HasHeard, IsBest | `tcCallerNotHeard`, `tcCallerAnyNamed` | On five nodes only the leader crashes, and an `Ack::Caller` commit is lost though the caller has it. Committed writes do not need this rule. |
| Before handover, a leader refuses plans and commits its whole log to the chosen node | *Choosing a leader and externalized liveness* | `World.p` RaiseToHandOver, HasQuit | `tcHandoverEarly`, `tcHandoverUncommitted`, `tcHandoverTakesPlans`, `tcHandoverTakenLate`, `tcHandoverLeadsAgain` | A planned switch loses a write, forks the old leader, or cannot elect the target. |
| Lost-record recovery takes the majority agreeing furthest (on the odd-sized list of the last two) | *If the record or a majority of the disks is lost* | `World.p` BestMajorities, CannotLead, ListsToTry | `tcLostAnyMajority`, `tcLostByList`, `tcLostLastList`, `tcLostListBefore`, `tcLostOlderList` | The operator promotes a log lacking an acknowledged commit. |
| After a lost record the controllers start only once the chosen leader's marker is committed | *If the record or a majority of the disks is lost* | `World.p` ChooserSteps, Acknowledge (`gated`); `PTst/Recovery.p` | `tcLostControllerAtOnce` | The other logs all rank the same, and one that lacks a commit is named. |
| The new record begins at a term above every earlier one | *If the record or a majority of the disks is lost* | `World.p` TermBefore | `tcLostFirstTermOne`, `tcLostFirstTermWaits` | An old leader that was not stopped acknowledges commits in a term of the new record, or a node in a higher term answers nobody. |
| A recovery that is begun again goes by the record there is, and that keeps its markers | *If the record or a majority of the disks is lost* | `World.p` BeginByRank, NewRecord | `tcLostRedoAsGone`, `tcLostMarkersDropped` | An abandoned tail is taken, though another log has the chosen leader's marker or a later term's. In both variants the operator also takes a log where the text says that nothing tells: with that rule alone he could only refuse. |
| A node that is on only one of the two lists is held back until the chosen leader's marker is committed, and then starts empty | *If the record or a majority of the disks is lost* | `World.p` ListOfRecord, StartControllers | `tcLostOneListStarts`, `tcLostOneListEmptied` | It misses a delete that vacuum dropped while it was out, or one more lost disk leaves no majority with data. |
| If the chosen leader cannot lead and no other log has a marker that the record holds, its log still counts to find the majority | *If the record or a majority of the disks is lost* | `World.p` NextBest | `tcLostNextByRank` | The others all rank the same, and one that lacks a commit is taken. |
| Pruning leaves the newest markers of earlier terms | *The term record* | `World.p` PruneMarkers, RankWhatIsLeft | `tcPruneAllOlder` | With a majority of the disks lost, an abandoned tail ranks the same as a log with later commits. |

### The SQL layer on a node: `sql`

| Rule | Where in the text | Where in the model | Fails without it | What goes wrong then |
|---|---|---|---|---|
| After an Unknown or a start, the node takes no new snapshot before a `catch_up()` begun since succeeds | *What a connection must see* | `Connection.p` `mustCatchUp()`, `nodeStarts()` | `tcConnNothingAfterUnknown`, `tcConnNodeForgets`, `tcConnOnlyItsOwn` | An INSERT gets 08007 (or the node restarts), the next read shows no row, and a second INSERT duplicates it. |
| The node keeps the leader's position when a catch-up ends early, dropping it on a later Unknown | *What a connection must see* | `Connection.p` `catchUpEnds()`, `nodeMustCatchUp()` | `tcConnAsksAgain`, `tcConnCancelDropsAsked`, `tcConnKeptForLaterUnknown` | A behind node refuses every read forever, or uses a stale position after a later 08007. |
| Waits before a snapshot are bounded and ended by cancel, `close()`, or server stop | *What a connection must see* | `Connection.p` `waitsMayEnd()`, `waitMayRunOut()` | `tcConnNoLimit`, `tcConnCancelDoesNotEndWaits`, `tcConnStopDoesNotEndWaits` | A read or server shutdown hangs when no leader is reachable. |
| `Committed` or refusal with `here = false` leaves its position on that connection; a write-nothing commit leaves nothing | *What a connection must see* | `Connection.p` `committed()`, `refused()` | `tcConnForgetsNotHere`, `tcConnRefusalLeavesNothing`, `tcConnLockLeaves` | A connection misses its own commit, retries too early, or stalls after a lock-only commit. |
| A new connection waits only on **orphaned** commits (disconnected sockets) and their unreached positions — never on healthy commits of other live connections | *What a connection must see* | `Connection.p` `settleWhatItWaitsFor()`, `returnsSuccess()` | `tcConnNewDoesNotWait`, `tcConnNewNotForRetry`, `tcConnKeepsNothing`, `tcConnNewWaitsForHealthy` | A reconnecting client duplicates an orphaned INSERT, or a healthy retrying `CREATE INDEX` stalls unrelated logins. |
| A `'local'` commit's position is kept until `node.snapshot()` shows it, and a committed snapshot waits for it at `Ack::Majority` | *What a connection must see* | `Levels.p` `leavesPosition()`, `waitsAtMajority()`, `nodeKeeps()` | `tcLevelAsBefore`, `tcLevelWaitsAsCommitted`, `tcLevelCreateAsDoesNotWait`, `tcLevelRefusalReplaces`, `tcLevelGoneLeavesNothing`, `tcLevelKeepsHighest`, `tcLevelNewFirstOnly`, `tcLevelPinNotChecked` | A session inserts at `'local'`, changes to `'on'` or runs `CREATE TABLE AS`, and misses its own row. |
| The published catalog is only ever replaced by a newer version | *Seeing another node's schema changes* | `Catalog.p` `act()`, step CatPublish | `tcCatPinStoresAny` | A slow `pin()` puts an older catalog over a newer one. |
| Each node uses a unique, never-reused hidden row-id node number (allocated in `TermRecord`) and seeds past older snapshots | *Hidden row ids that nodes cannot share* | `RowIds.p` | `tcIdSharedRange`, `tcIdSeedLatestOnly`, `tcIdNumberMoved` | Concurrent or post-restart inserts collide with 23505 or 40001 on a PK-less table. |

## Running the checks

*Scope note:* The P models above verify majority-committed safety, committed-only
`node.snapshot()` visibility, uncommitted `db()->snapshot()` base/wait safety
(`B1`–`B4`), offline tail rewind + vacuum-floor clamping, and SQL `LiveCatalog`
/ connection-wait / row-id safety. `World.p`'s `HandoverSteps()` still models
leader-driven `hand_over()` (verifying the core drain-before-raise and
commit-to-target safety invariants; in the doc, pre-drain catch-up and
`Raise -> PROMISE -> Name` are driven by the external controller). What an
`Ack::Caller` commit survives is modelled for three, four and five nodes
(`failover/PTst/Callers.p`), not proven for any size, and without lost disks or
membership changes. `max_uncommitted_writes` / `max_uncommitted_bytes`
backpressure caps, and `EntryType::VacuumFloor` on-disk persistence are
verified in engine and cluster integration/crash tests when those components
are implemented.

```
bytecaskdb-cluster/model-check/run.py                         # everything
bytecaskdb-cluster/model-check/run.py --validate-only         # fast static validation (no P/Java)
bytecaskdb-cluster/model-check/run.py failover                # one model (all 451 rows)
bytecaskdb-cluster/model-check/run.py failover --tier pr      # curated PR subset (~5-20 min per CI shard)
bytecaskdb-cluster/model-check/run.py failover --shard 1/4    # 1-indexed shard for parallel runs
bytecaskdb-cluster/model-check/run.py failover tcCommits      # one check, with its output
bytecaskdb-cluster/model-check/run.py sql --sch-pex random    # override PEx scheduler strategy (dfs or random)
```

It exits with 1 if any row is not as expected. It builds in
`build/cluster-model-check/` and leaves nothing here. `failover` alone takes about two
and a half hours (sharded 1/6..6/6 in `.github/workflows/cluster-models-nightly.yml`).
One exhaustive check may use 4 GB, and one runs for every four cores, so limit the memory
of the whole run on a machine that does other work.

CI runs `.github/workflows/cluster-contract.yml` on PRs touching cluster docs, contract,
or models (`scripts/check_cluster_contract.py`, `scripts/check_cluster_quotes.py`,
`run.py --validate-only`, plus parallel jobs for `outcomes`, `sql`, and
`failover --tier pr --shard 1/4` to `4/4`), and
`.github/workflows/cluster-models-nightly.yml` runs the full sharded `failover` suite and
both PVerifier proofs nightly. Running PEx/PVerifier locally needs:

- P 3.1.0: `dotnet tool install --global P --version 3.1.0` (.NET SDK 8);
- a JDK 17 and Maven, for PEx;
- for the two proofs, [UCLID5](https://github.com/uclid-org/uclid) built on JDK 11 from
  commit `a4e4e7a22780833c86d6a650af2fcf88a7d00a06` as `uclid` (its `--version` string
  still reports `0.9.5`, but the 2018 `v0.9.5` release zip cannot parse P 3.1's
  `datatype` syntax) and [Z3](https://github.com/Z3Prover/z3) 4.12.2 as `z3` on the
  `PATH`, with Z3's Java library on `LD_LIBRARY_PATH`.

`run.py` works around three things in P 3.1, each explained where it does: the verifier can
hang on long output, its time limit is read in the wrong unit, and it accepts proofs that
leave an invariant unchecked at the start. For the last one it reads the proof itself and
fails if an invariant is not covered, and it checks that `false` cannot be proven.

To read a counterexample, run the one check. For an exhaustive one the trace is
`build/cluster-model-check/<model>/PCheckerOutput/pex-<check>/PEx/*.txt`: its `<PrintLog>`
lines are the steps in order, and `<ErrorLog>` names the property.

## Changing a model

- Quote the exact sentence of the design document next to the step that follows it using
  `// > [cluster] "..."` (for `bytecaskdb-cluster/docs/cluster_design.md`) or
  `// > [sql] "..."` (for `bytecaskdb-sql-layer/docs/cluster_design.md`), with optional
  `*Section Heading*` references. `scripts/check_cluster_quotes.py` enforces verbatim
  matches in CI.
- Update `bytecaskdb-cluster/CONTRACT.md` when adding or changing a guarantee or check,
  and verify with `scripts/check_cluster_contract.py`.
- A new rule gets a row that fails without it, or a line that says that nothing does.
- Name a sampled test so that no other test's name starts with it: `p check -tc` takes a
  prefix.
- Give a proof's `using` only what is proven above it. `run.py` refuses anything else.
- After editing comments in `proof-*/PSrc/`, run `run.py --validate-only` to confirm every
  mutant patch still applies with `--fuzz=0`.

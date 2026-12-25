# Commit pipeline — overlapping the next batch with the in-flight fdatasync

Status: **implemented**, validation gate passed; see [Results](#results).
Date: 2026-09-14
Tracking: [gustavoamigo/bytecaskdb#70](https://github.com/gustavoamigo/bytecaskdb/issues/70)
Depends on: hand-off-after-every-batch `WriteGroup` (branch `write-group-handoff-every-batch`).
Reference shape: MariaDB InnoDB `storage/innobase/log/log0sync.cc` (`group_commit_lock`),
used twice in `log0log.cc` as `write_lock` and `flush_lock`.

## Problem

On a flush-bound disk the write path is idle for ~11% of every commit cycle.
Measured on the sysbench `oltp_write_only` run (8 clients, 4-vCPU Azure VM,
uprobe on `DB::execute_slots`, 7887 batches, 23.3 s):

| Leader phase per batch | µs | On the disk's critical path? |
|---|---:|---|
| fdatasync | 2253 | yes (the disk is working) |
| phase 1: validate + radix-tree apply | 177 | yes, but the disk is idle |
| phase 2: pwritev (page cache) | 22 | yes, disk idle |
| phase 3: publish state, fill results | 6 | yes, disk idle |
| gap: broadcast, hand-off, next leader wakes | 72 | yes, disk idle |
| **cycle** | **2530** | disk busy 89% |

InnoDB's gap between one fdatasync's exit and the next redo write is 28 µs on
the same host. Its client threads do the equivalent of phase 1 (copy the mtr
into the log buffer) before they join the group; the group leader only writes
and flushes.

The 277 µs of non-fdatasync time is not CPU we can remove. It is serial work
that sits between two flushes. The fix is to move it *beside* the flush.

## Why a pipeline can lose

The previous attempt found the pipeline machinery cost more than it saved.
The likely mechanism: every thread wake-up that lands between "flush N
returns" and "flush N+1 is issued" is disk-idle time, and a design with a
dedicated sync thread pays two of them per commit (writer → syncer, syncer →
writer). Measured on this VM with a two-thread condvar ping-pong (3 runs,
20 000 hops each):

| one-way condvar wake | µs |
|---|---:|
| p50 | 9.2 – 9.9 |
| p90 | 11.5 – 14.7 |
| p99 | 27 – 29 |
| max | 319 – 540 |

Two wakes per commit cost 20–60 µs against a 2253 µs flush here, which is
noise. Against a 100 µs NVMe flush the same two wakes are 20–60% overhead, and
if the earlier attempt was measured on fast storage that alone explains a
loss. The design below therefore has these constraints:

1. No new thread.
2. Zero wake-ups on the flush critical path when a single writer is active
   (the lone-writer path must be byte-for-byte today's path).
3. At most one wake-up on the flush critical path under contention, and it
   is the *same* wake-up the current design already pays for the hand-off.
4. Durability before visibility is kept exactly. Readers never see a state
   that contains a non-durable `sync=true` entry.

## Design

### Two heads instead of one

Today there is one `EngineState` pointer, `state_`. A batch builds a transient
on it, appends, fdatasyncs, and publishes. The pipeline splits that into two
pointers over the same persistent chain:

| pointer | who writes it | who reads it | meaning |
|---|---|---|---|
| `state_` (published) | the flush role, barrier ops | readers, `snapshot()`, `durable_sequence()` | every `sync=true` entry in it is durable |
| `head_` (prepared) | stage-1 leaders under `write_mu_` | stage-1 leaders, the flush role (atomic load) | latest state produced by phase 1 + 2; may contain entries still in the page cache |

Invariant: `state_` is an ancestor of `head_` in the state chain, so
`state_->next_seq <= head_->next_seq`. When no flush is in flight and nothing
is pending, they are the same state. The persistent radix tree makes this free:
a state is an immutable value, "building on the unpublished head" is what
`transient()` already does, and publishing is a pointer store.

Two more words of state:

- `sync_high_seq_` — highest sequence appended by a `sync=true` slot. Written
  under `write_mu_`, read atomically. Decides whether a flush needs an
  `fdatasync` at all.
- `flush_in_flight_` — `atomic<bool>`, the flush role. Whoever wins the
  exchange runs `flush_once()`; no thread owns the role permanently.

### Stage 1 — unchanged `WriteGroup`, executor stops before fdatasync

(Since superseded for stage 1: batches queued behind a running one are now
run by a committer thread rather than handed to a queued writer — see
*Write path — group commit* in `docs/bytecask_design.md`. Stage 2 is
unchanged.)

`WriteGroup` stays as it is after the hand-off-every-batch change: a leader
takes the queue, runs the executor once, marks its batch done, hands leadership
to the queue head in the same broadcast. What changes is the executor,
`DB::execute_slots`:

```
lock write_mu_
  current = head_                       (was: state_)
  reject if degraded / follower         (unchanged)
  t = current->transient()
  phase 1: execute_slot per slot        (unchanged)
  phase 2: file.append_entries          (unchanged)
  if t.is_rotation_needed:              → barrier path, see below
  S = t.persistent()
  head_ = S
  if any_sync: sync_high_seq_ = S->next_seq - 1
unlock
```

It no longer fdatasyncs, no longer publishes, no longer sets `durable`. The
leader's client thread is back in `apply_batch` after ~200 µs instead of
~2.4 ms, and the next leader is already running phase 1 for the batch that
will share the *next* flush.

### Stage 2 — `commit_wait`, the flush role, `flush_once`

`apply_batch` after `submit()` returns:

```
commit_wait(slot):
  target = slot.result->sequence, want_durable = slot.opts.sync
  loop:
    p = load_state()                                      // published
    if want_durable ? p->durable_seq >= target
                    : p->next_seq  >  target:
      slot.result->durable = p->durable_seq >= target;  return
    if flush_error_: rethrow it
    if !flush_in_flight_.exchange(true): flush_once()     // I am the flusher
    else: wait on durable_cv_                             // someone else is
```

```
flush_once():                                             // no write_mu_
  S = atomic_load(head_); p = load_state()
  need_sync = sync_high_seq_ > p->durable_seq
  if need_sync:
    S->active_file.sync()                                 // the only fdatasync
    counters_.fsyncs++
    on error: degrade path (below); return
  S' = copy of S (O(1): shared roots + a few integers)
  S'->durable_seq = need_sync ? S->next_seq - 1 : max(S->durable_seq, p->durable_seq)
  store_state(p, S')                                      // existing invariant checks
  flush_in_flight_ = false
  durable_cv_.notify_all()
```

What this buys, per flush, on the disk's critical path:

| step | today | pipelined |
|---|---:|---:|
| phase 1 + 2 of the next batch | 199 µs | 0 (overlapped with the previous fdatasync) |
| publish | 6 µs | ~6 µs (state copy + `store_state`) |
| hand-off / wake of the next flusher | 72 µs | one condvar wake, 10–28 µs |
| fdatasync | 2253 µs | 2253 µs |
| **cycle** | **2530 µs** | **~2290 µs (+10%)** |

The single wake is the waiter that wins `flush_in_flight_` after the
completing flusher's broadcast. It is the same broadcast the current design
uses to hand leadership to the next `WriteGroup` leader; it just now carries
the flush role instead. InnoDB's `group_commit_lock::release` does exactly
this, with the refinement that it wakes the next leader *first* and by a
per-waiter semaphore rather than a broadcast — the same refinement is
available here if the thundering herd shows up in context-switch counts (see
[Costs](#costs-and-open-points)).

Batch formation moves from the hand-off policy to the disk: a flush covers
everything appended while the previous flush ran. Under closed-loop clients
that is the same "~4 per flush" InnoDB shows, and no client waits more than
two flushes: the writer that appends during flush N is covered by flush N+1,
which starts the moment N returns.

**Lone writer** (engine_bench `Put/Sync`, single connection): stage 1, then
`commit_wait` finds the flag clear, flushes inline on its own thread. No wake,
no extra syscall, no thread. This is today's path with the fdatasync moved
from one function to the next.

**`sync=false`**: waits until the published `next_seq` covers it. If no flush
is in flight it takes the role and publishes without an fdatasync (today's
NoSync path, same work). If a flush is in flight it waits for that flush to
end and is published with the next `flush_once`, which fdatasyncs only if a
`sync=true` slot landed behind it. Visibility latency ≤ one flush in the
mixed case; unchanged in a pure NoSync workload. `CommitResult::durable`
keeps its meaning: `durable_seq >= sequence` at publish.

**Sync-only write** (`apply_batch({.sync = true}, WritePlan{})`, or any
synced plan that appends nothing): stage 1 appends nothing but, if the head
holds sequences above the published `durable_seq`, raises the head's
`sync_requested_seq` to its last sequence; stage 2 then waits in
`commit_wait` for that target like a synced writer. `flush_pending` runs
when the head asks for a sync even if it holds no new entries — the
unsynced writes may all be published already, by flushes that did not sync
them. A caller writing with `sync=false` uses it to bound what an OS crash
can lose. It holds the flush role across its fdatasync like any synced
flush, so `sync=false` writers arriving meanwhile wait for it.

**Snapshot conflict checks** (`validate_preconditions`) run against `head_`,
so a plan sees every earlier stage-1 write including ones not yet durable.
That is the serial order, exactly as slot 2 sees slot 1 inside today's batch.
If those earlier writes later fail their flush, the dependent plan fails
too — see below. Snapshots handed to clients come from `state_` and never
contain non-durable sync entries.

**When a conflict is reported.** A plan that loses to a write `head_` holds
but `state_` does not is rejected — correctly — but no snapshot can show a
retry what it lost to until that write is published, so every retry until
then is rejected the same way. Before the pipeline this could not happen:
the fdatasync ran under `write_mu_`, so a competing plan was validated only
after the earlier write was published. With immediate rejection, a caller's
retry loop spun through the whole flush of the write it lost to — the CAS
benchmark's average attempts went from 1.0 to 7–350 with the pipeline, at
a 1 % true collision rate. So `apply_batch` reports such a conflict once the
write it lost to is published (`settle_unappended`): the first moment a
retry can make progress, and the moment the conflict was reported before
the pipeline. A plan the published state refutes as well returns at once,
since its retry has something new to see. Nothing is written either way,
and a non-conflicting plan keeps the full pipelining. Backoff under genuine
contention remains the caller's job (`CONTRACT.md`, *Conflict Safety*).

**A plan that appends nothing rests on the head too.** The same wait
covers every plan that appends nothing: a conflict, and guards that held
with nothing to write. Its outcome may rest on a head entry that is not
yet published, and that entry's flush may fail. A plan that appends
something inherits the failure through `commit_wait`; one that appends
nothing would otherwise return an answer drawn from a write that is then
unseen. Before #672 a `del` that found only a failed `del`'s tombstone
returned `nullopt`, and the key was still there. So the plan waits for the
entry it rests on — the entry it lost to, or the latest entry its guards
read — and throws `DbDegraded` if the engine refuses writes before
that entry is published. When the published state gives the same outcome
(a `del` of a key neither holds), the plan rests on what readers already
see and returns at once. The published state is asked again at each
publication, not only at the start. A deleted key has no entry to name the
write that won, so its conflict rests on the head's latest entry, which may
belong to the flush after; asking again ends the wait at the flush that
publishes the delete.

### Failure: the fdatasync returns an error

Today (classes F/G): the batch's slots get the `system_error`, `next_seq` is
not published, the engine degrades, `resume()` scans the active file. The
pipeline keeps that, widened to "every writer appended since the last
successful flush", because all of them built on an unpublished state:

```
degrade path in flush_once (takes write_mu_ — rare path, waits ≤ one stage-1 batch):
  err = published->transient(); err.apply_degrade(...)
  D = err.persistent(); store_state(published, D); head_ = D
  flush_error_ = current_exception(); flush_in_flight_ = false
  durable_cv_.notify_all()
```

Waiters whose target is above the published `durable_seq` rethrow
`flush_error_`. New writers are rejected at stage 1 by `head_->degraded`
(the existing check, now against `head_`). `resume()` clears `flush_error_`
after it republishes. Bytes appended by the failed group and by later stage-1
batches are on disk unpublished, which is the same shape `resume()` already
handles for class F. Nothing that was published is non-durable, so
recovery-equivalence holds without a new rule.

`head_` is written by the degrade path under `write_mu_` so that a stage-1
leader cannot advance it past the degraded state concurrently.

### Barrier operations: `drain()`

Rotation, `create_manifest`, `resume`, vacuum's syncs and removals, `set_mode`, `ingest`,
and `~DB` all assume the state they load is the latest and fully durable. They
get one primitive:

```
drain():                       // caller holds write_mu_; no new stage 1 can start
  loop:
    p = load_state()
    if p->next_seq == head_->next_seq && sync_high_seq_ <= p->durable_seq: return
    if !flush_in_flight_.exchange(true): flush_once()   // do it myself
    else: wait on durable_cv_
```

After `drain()`, `state_` and `head_` are the same state and everything is
durable; the operation then runs today's code verbatim and finishes by
setting `head_` to whatever it published. Rotation is the one that matters for
latency: the stage-1 leader whose append crosses `max_file_bytes` calls
`drain()` from inside the executor, then runs today's phase 3 (sync, seal,
create, publish) inline and marks its own batch durable. Cost: one extra wait
of at most one in-flight flush, once per 64 MiB. This also keeps the "which
file do I fdatasync" question trivial: after any rotation `head_ == state_`,
so all non-durable bytes are always in `head_->active_file`.

`drain()` and `flush_once()` never take `write_mu_` on the success path, so a
barrier holding `write_mu_` while it waits cannot deadlock the flusher. The
degrade path does take `write_mu_`; when `drain()` runs `flush_once()` inline
it already holds it, so the degrade helper has to be callable with the lock
held (one body, two entry points).

### What does not change

- Readers, `snapshot()`, iterators, `changes_since`: they read `state_`.
- `WriteGroup`, `SoloWriter`, `Slot`, routing (`solo`, `kGroupWriteMaxBytes`).
- Phase 1 and 2 of `execute_slots`, `execute_slot`, `TransientEngineState`.
- `store_state` invariant checks and its `durable_cv_` notification.
- `durable_sequence()`; `commit_wait` is the same wait with an error path.
- The single-threaded build: nothing can be in flight, so `commit_wait`
  always flushes inline. No `#ifdef`.
- On-disk format, recovery, hint files, vacuum's scan/copy phase.

Net new: `head_`, `sync_high_seq_`, `flush_in_flight_`, `flush_error_`,
`flush_once()`, `commit_wait()`, `drain()`. Net removed from `execute_slots`:
phase 3 except the rotation barrier. The `WriteGroup` doc comment about
"batch formation happens during the running batch's fdatasync" stays true and
becomes the whole point.

### Timeline

```
disk      ██████ flush N ██████|██████ flush N+1 ██████|██████ flush N+2 ██████
                                ^ issued by the waiter that wins the role
                                  ~10–28 µs after flush N returns

leader A  [phase1+2 batch N]──flushes N────────────────┘ returns, broadcast
leader B          [phase1+2 batch N+1]────wait─────────┘ wins the role, flushes N+1
leader C                    [phase1+2 batch N+2]───────wait──────────────┘ flushes N+2
clients   …arrive, queue, get applied by the current leader, wait on durable_cv_…
```

Phase 1 + 2 for N+1 runs entirely inside flush N. The 177 + 22 µs leave the
critical path; the 72 µs hand-off becomes the 10–28 µs role wake.

## Expected gain

From the measured cycle: 2530 µs → ~2290 µs, a ceiling of about +10% on
`oltp_write_only` at 8 clients if batch sizes hold (they should: a flush
covers whatever arrived during the previous one, which is what sets InnoDB's
~4). The paired runs after the hand-off change put ByteCaskDB at ~0.90 of
InnoDB on `write_only`; +10% is parity. InnoDB's own cycle is 28 + 148 (an
O_DIRECT pwrite on the critical path) + 2150 = ~2326 µs; a page-cache pwritev
overlapped with the flush has no such term.

Do not extrapolate to `oltp_insert`: its phase 1 is smaller (98 µs gap,
groups of 3.8 vs 3.99) and the two paired runs were polluted by a vacuum and
a 190 ms stall. Measure it separately.

## Costs and open points

- **Double wake per member under contention.** A `WriteGroup` member is woken
  once when its stage-1 batch is done, goes to `commit_wait`, and sleeps again
  on `durable_cv_` until its flush lands. Today it is woken once. Bound: one
  extra futex wake per commit, ~10 µs of CPU, off the critical path. At 2 000
  tps that is 2% of one core. If context-switch counts show it matters, the
  fix is InnoDB's: a per-slot semaphore and a waiter list so the flusher wakes
  exactly the slots it covered and the next leader only. Not in the first cut.
- **Thundering herd on `durable_cv_.notify_all()`.** Same as today's
  `WriteGroup` broadcast, same bound as above, same fix.
- **Reclaim moves.** The old published state is dropped by the flusher's
  `store_state` on a client thread that is about to return anyway, or by
  reader caches as today. Not on the flush critical path, since the flusher
  publishes and then releases the role before the drop.
- **Latency under one flusher per flush.** A writer's worst case is two
  flushes (remaining part of N, all of N+1), the same as InnoDB and no worse
  than today's leader-runs-batch-of-7 case.
- **The `S'` copy is O(1).** `EngineState` (`internals.cppm`) is two
  `PersistentRadixTree`s behind defaulted copy constructors (a root refcount
  bump each), four integers, a mode, a flag, and the degraded-reason string.
- **Not chosen: relax durability-before-visibility** (publish after pwritev,
  advance `durable_seq` later). It would remove the two-heads distinction but
  breaks CONTRACT.md's "sync=true is on disk before it is visible", which is
  the property the whole failure-mode story rests on.
- **Not chosen: dedicated flusher thread.** Saves the 10–28 µs role wake on
  the busy path but adds two wakes to the lone-writer path unless there is
  also an inline-when-idle branch, which is two flush paths instead of one.
  Revisit only if the measured residual gap is what stands between the
  pipeline and parity.
- **Not chosen: concurrent fdatasyncs relying on the block layer to merge
  flushes.** Possibly the least machinery of all — each stage-1 leader just
  calls fdatasync itself and the kernel coalesces — but it depends on ext4 and
  blk-flush behaviour that has not been measured here, and it doubles
  fdatasync syscalls. Worth a micro-benchmark some day; not needed for this
  design.
- **Not chosen: per-writer stage 1 without `WriteGroup`** (each writer
  applies its own slot under `write_mu_`). Simpler still, and it removes the
  double wake, but the leader-applies-all batching is what protects
  `PutMT/Sync` at 16–64 zero-think-time writers. Evaluate after the pipeline
  lands, using the same benchmark.

## Validation

Hypotheses, each with the measurement that decides it. All engine-vs-engine
numbers come from paired alternating runs in one time window; this host
drifts ~20% per hour.

| # | Hypothesis | Measurement | Pass |
|---|---|---|---|
| H1 | Non-fdatasync time on the flush critical path drops from 277 µs to ≤ 45 µs per flush | bpftrace: uprobe on `flush_once`, `fdatasync` exit → next `fdatasync` enter, same script shape as `bccycle.bt` | median gap ≤ 45 µs |
| H2 | `oltp_write_only` improves by the overlapped share | 3 paired reps, 8 threads, 20 s, alternating engines | ByteCaskDB/InnoDB ≥ 0.95 in every rep (from ~0.90) |
| H3 | Lone-writer latency unchanged | `engine_bench` `Put/Sync`, `Del/Sync`, 1 thread, before/after | within 2% |
| H4 | High-concurrency sync throughput not hurt by the second wake | `engine_bench` `PutMT/Sync` 2–64 threads before/after; `ctxt` per commit from `/proc/<pid>/status` | within 5% at every thread count |
| H5 | Transactions per flush hold at ~4 | `group_writer_coalesced / fsyncs` from `stats()`, before/after | ≥ 3.8 |
| H6 | `oltp_insert` does not regress | same paired protocol as H2 | ratio not lower than before |

Decision rule: H1–H3 must pass; H4–H6 must not fail. Otherwise revert. The
change is contained (one executor, one wait, three helpers), so a revert is a
single commit.

Cheap pre-check before writing any of it:

- Re-run `bccycle.bt` on the merged hand-off branch to refresh the baseline
  row of the table above; the 2530 µs cycle predates the merge.

## Tests

- **Durability before visibility, pipelined**: fault-injection hook that
  blocks inside `fdatasync`; a second writer appends behind it; assert the
  first write is not visible from `get()`/`snapshot()` until the hook
  releases, then both are visible and `durable_sequence()` covers both.
- **Flush failure fails everyone since the last flush**: inject
  `io_data_file_sync` once while a second batch is queued; assert both
  callers get `system_error`, the engine is degraded, nothing is visible,
  `resume()` recovers all appended entries. Extends the existing F-class
  proof case from one batch to two.
- **`sync=false` behind an in-flight flush** becomes visible after the flush
  and reports `durable` correctly.
- **Rotation barrier**: `max_file_bytes` small enough to rotate mid-run with
  a flush in flight; model-based recovery tests (`[model]`) unchanged and
  green under serial and parallel recovery, since on-disk shape is unchanged.
- **Snapshot conflict against a pending write**: plan A puts k; before A's
  flush lands, plan B with `ensure_unchanged(k)` from an older snapshot must
  be rejected — and the rejection reported only once A's write is
  published, never before (see *When a conflict is reported*).
- **Lone writer never waits on a condvar**: assert via the existing
  `WriteGroup` test hooks or a counter that a single-threaded `Put/Sync` runs
  `flush_once` on the calling thread.
- **Proof matrix** (`tests/proof`): expected `next_seq`/visibility deltas for
  F/G are unchanged in the single-threaded harness because stage 1 and the
  inline flush run on the same thread there.

## Documentation to update on implementation

- `docs/bytecask_design.md`: "Write path — group commit" (three-phase
  diagram becomes stage 1 / stage 2), "Durability before visibility" (drop
  "`write_mu_` is held across the entire write including `fdatasync`"; state
  the two-heads invariant), `durable_seq` section (advanced in `flush_once`).
- `CONTRACT.md`: I/O failure safety — "every writer appended since the last
  successful flush" receives the error; `durable_seq` "only advanced after
  successful fdatasync" now names `flush_once`.
- `README.md` Architecture: the write-path sentence about durability before
  visibility stays true; add one sentence that the next batch is prepared
  while the current flush is in flight.

## Implementation plan

Branch `commit-pipeline`, worktree `../bytecaskdb-pipeline`, based on
`4742430` (hand-off after every batch). Baseline: `bytecask_tests` green at
that commit, `engine_bench` built from it and kept as `engine_bench.baseline`.

Refinements to the design above, found while planning against the code:

1. **`sync_requested_seq` is a field of `EngineState`, not a separate
   atomic.** The transient records the highest sequence written by a
   `sync=true` slot; `persistent()` carries it into the head. Whether a flush
   is owed is then a property of the state being flushed
   (`S->sync_requested_seq > published->durable_seq`) with no cross-atomic
   ordering to get right. It also gives one new always-on publish invariant
   in `store_state`: `durable_seq >= sync_requested_seq`. A state that
   violates it contains a non-durable sync write; publishing it is exactly
   the bug this design must not have, so the check degrades instead.
2. **Only the flush-role holder publishes.** Every other publisher (barrier
   ops, the executor's failure paths, `deem_as_degraded`) runs under
   `write_mu_` and calls `drain()` first, so it never races a flush that is
   about to `store_state`. Degraded states on failure paths are built from
   the *published* state, never from the head.
3. **Degraded stops the pipeline.** `flush_once` and `drain` return without
   publishing when the published state is degraded; `commit_wait` rethrows
   the recorded flush error if there is one, else throws `DbDegraded`.
   Nothing waits forever.
4. **One counter**: `bytecask.commit_wait_blocked`, incremented when a
   writer sleeps behind an in-flight flush. Zero for a lone writer; the
   lone-writer test asserts it.

Steps, in order. No test or invariant is weakened at any step; a red test
means the code is wrong.

| # | Step | Done when |
|---|---|---|
| 0 | Worktree, baseline build, baseline test run, baseline `engine_bench` binary | done: 1467 cases green in 3m51s at `4742430` |
| 1 | `sync_requested_seq` in `EngineState` / `TransientEngineState` (`note_sync_requested`, `transient()`, `persistent()`); publish invariant in `store_state`; check in `validate_state_consistency` | done |
| 2 | DB members `head_`, `flush_in_flight_`, `flush_error_`; `load_head`/`store_head`; `flush_pending`, `flush_once`, `finish_flush`, `flush_failed`, `commit_wait`, `quiesce` + RAII `FlushRole` | done |
| 3 | `execute_slots`: phases 1–2 unchanged; failure paths `quiesce()` + degrade from published; rotation = `quiesce()` + existing phase 3; else `store_head`. `apply_batch` calls `commit_wait` after `submit` | done; first full run caught one bug (below), fixed with no test edits |
| 4 | Barrier ops: `create_manifest`, `resume`, `vacuum_commit` callers, `set_mode`, `ingest`, `~DB`, `flush_hints`, `deem_as_degraded` | done: 1467 cases green, 3m50s |
| 5 | New tests from the [Tests](#tests) section, using `test_before_flush_sync_` (a `BYTECASK_TESTING` hook that blocks inside `flush_pending` before the fdatasync) | done: 8 cases, 1475 green |

What the first full run caught. The head chain does not learn about flushes,
so after a flush the head still carries the pre-flush `durable_seq`. The
first cut had barrier operations (`set_mode`, `vacuum_commit`, ...) build
their new state from the head, which would have published a state with a
regressed `durable_seq`. The pre-existing regression check compares against
the state the operation was built from, so it could not see it; the new
`durable_seq >= sync_requested_seq` check fired in 15 replication proof
cases. Fix: barrier operations run after `quiesce()`, when the published
state covers the head, and build from the published state. Only
`execute_slots` derives from the head, and there the stale field is
harmless: `flush_pending` publishes `next_seq - 1` after an fdatasync and
`max(head, published)` otherwise, and the rotation path calls `apply_sync`.
The doc's earlier `advance_head` / `drain` names became `store_head` /
`quiesce`; `quiesce` returns the role as an RAII guard whose destructor
resets the head to the published state, and barrier operations use a
`WriteBarrier` that owns `write_mu_` and that guard in the right order.

Review changes (PR #73): the settle moved from `flush_pending` to the
`commit_wait` path only, since `quiesce()` callers hold `write_mu_` and
would block the leader they wait for; `head_` is now written only under
`write_mu_` (the unlocked resets on the degrade paths are gone — stage 1
rejects on the published state, and a batch that raced past that check
errors in `commit_wait`); `flush_pending` assigns `published->durable_seq`
on a NoSync-only publish, since the head's value is never ahead of it; the
`commit_wait` predicate checks coverage directly instead of pointer
inequality.

Coverage round: the diff coverage report pointed at a real ordering gap in
`flush_failed`, which published the degraded state before recording the
error, so a waiter could observe "degraded, no error" and get `DbDegraded`
where the contract promises the I/O error; both now happen under one
`durable_mu_` hold, the same mutex `commit_wait` checks under. The report
also removed two pieces of dead code (`FlushRole`'s move constructor,
never used since `quiesce()` returns a prvalue; an unused accessor) and
one unreachable branch (a degraded head under a non-degraded published
state). Two reachable paths gained tests through a `test_publish` seam:
admission of a batch that entered the write group before a flush failure,
and the publish invariant's degrade branch.
| 6 | `scripts/run_sanitizer.sh thread` and `address` | done before the settle (1475 cases, 0 reports each); rerun after it below |
| 7 | H3/H4: `engine_bench` `Put/Sync`, `Del/Sync`, `PutMT/Sync` 2–64 threads, baseline vs new, same window | done, see [Results](#results) |
| 8 | H1/H2/H5/H6: plugin built from this branch, paired sysbench, cycle trace | done, see [Results](#results) |
| 9 | `bytecask_design.md`, `CONTRACT.md`, `README.md`; this doc's status; issue #70 | done |
| 10 | Diff and results presented; commit only on explicit approval | — |

## Results

### H3/H4 — `engine_bench`, baseline `4742430` vs this branch

Same host, binaries alternated per repetition, three repetitions, median
shown, ratio = new / baseline. Dataset 50 000 keys, files on the root disk.

**First cut (no settle).** Lone writer unchanged; multi-writer sync
throughput 23–27% *lower* at 4–16 threads. A probe with the engine's own
counters (8 zero-think-time writers, 5 s) showed why: the fdatasync rate was
the same (~430/s) but each flush covered fewer commits, 4.15 vs 4.75, and
stage-1 batches were tiny (1.7 slots). Writers released by a flush re-enter
within microseconds but need a stage-1 batch before they are in the head,
and the next flush started the instant a waiter won the role, so they
slipped to the flush after. In the old design they only had to enqueue,
which is cheaper than the next leader's wake-up, so they made the batch.

**Fix, validated by the same probe.** `flush_pending` lets slots already
inside the `WriteGroup` finish stage 1 before capturing the head, bounded
by `kFlushSettleMax` (200 µs). Commits per fdatasync at 4/8/16 writers:
2.51/4.75/10.6 (baseline) → 3.96/7.78/15.4; fdatasync rate unchanged.

| benchmark | ratio new / baseline |
|---|---:|
| Put/Sync (1 thread) | 1.01 |
| Del/Sync (1 thread) | 0.98 |
| PutMT/Sync, 2 threads | 1.09 |
| PutMT/Sync, 4 threads | 1.46 |
| PutMT/Sync, 8 threads | 1.63 |
| PutMT/Sync, 16 threads | 1.37 |
| PutMT/Sync, 32 threads | 1.30 |
| PutMT/Sync, 64 threads | 1.37 |

H3 (lone writer within 2%) passes. H4 (multi-writer within 5%) passes with
margin: the pipeline is faster at every thread count, because a flush now
covers every commit that was waiting when it started, not just those that
happened to be queued before the leader's wake-up.

### H2/H6 — MariaDB sysbench, baseline vs this branch

`run-sysbench.sh --engines=bytecaskdb,innodb --workloads=oltp_write_only,oltp_insert
--threads=8 --time=20`, 5M rows, run in full from each worktree (each builds its
own plugin against its own `libbytecask.a` and prepares its own data), in the
order baseline, pipeline, pipeline, baseline. InnoDB is the same-window control.

| run | BC write_only | InnoDB write_only | BC / InnoDB | BC insert | InnoDB insert | BC / InnoDB |
|---|---:|---:|---:|---:|---:|---:|
| baseline rep 1 | 1343 | 1051 | 1.28 | 1667 | 2067 | 0.81 |
| pipeline rep 1 | 1997 | 1107 | 1.80 | 2010 | 2091 | 0.96 |
| pipeline rep 2 | 2001 | 1280 | 1.56 | 1974 | 2120 | 0.93 |
| baseline rep 2 | 1517 | 1281 | 1.18 | 1696 | 2091 | 0.81 |

Pipeline over baseline: write_only +32% to +49%, insert +16% to +21%. H2
(ratio to InnoDB ≥ 0.95 on write_only) and H6 (insert ratio not lower) pass.
InnoDB's own write_only numbers are lower than in the September analysis
(1051–1281 vs ~2000); the disk was in a slower phase, which is why only
same-window ratios are compared. The gain is larger than the +10% ceiling
the design predicted because the settle also grows the groups, which the
prediction held constant.

### H1/H5 — cycle trace on the pipeline instance

bpftrace on the ByteCaskDB `mariadbd` during a 20 s `oltp_write_only` run,
8 threads, gap = fdatasync exit to the next fdatasync enter (any thread):

| metric | before | pipeline |
|---|---:|---:|
| gap mean | 281 µs | 65 µs |
| gap median | 128–256 µs bucket | 32–64 µs bucket |
| fdatasync mean | 2253 µs | 2309 µs |
| disk busy | 89% | 97% |
| transactions per fdatasync | 3.88 | 4.00 |

H1 (median gap ≤ 45 µs) passes at the bucket resolution available; the mean
is above it because the settle wait shows up in the 128–512 µs buckets
(~13% of flushes). H5 (≥ 3.8 per fdatasync) passes.

### Sanitizers

`scripts/run_sanitizer.sh thread` and `address`: 1475 cases, no reports,
run twice — before and after the settle change to `WriteGroup`.

## The serial section at 48 cores

Stage 1 runs one batch at a time under `write_mu_`. Once it is saturated,
write throughput is `1 / its cost per commit`, whatever the thread count.
That is what capped ByteCaskDB on HammerDB TPROC-C on a 48-vCPU host
(c6id.12xlarge, 96 warehouses): level with InnoDB at 14 users, 22% behind at
48 (424,518 vs 542,094 NOPM), with the host 62% idle. Timers in the
group-commit path, with the data on a RAM disk, put stage 1 at 93–97% busy
at ~60 µs per commit, which caps commits at ~16,600/s: what MariaDB's
`Com_commit` showed.

On that host the committer's profile split the 60 µs as: key directory work
(descents, leaf edits, path copies, node allocation) about two thirds;
validation 14% of it; the append (`pwritev`, the buffer-pool copy, CRC)
17–23%; the rest allocator and kernel.

`bytecask.group_writer_busy_us` measures stage 1 directly: over elapsed time,
how busy it is; over `group_writer_coalesced`, its cost per write.
`benchmarks/commit_probe.cpp` reproduces the TPROC-C commit without MariaDB:
closed-loop threads, each a snapshot, 10 reads, 10 updates and 12 inserts
committed with `sync = false`, beside one empty `sync = true` commit a second
(the plugin's interval sync). It reports commits/s, batch shape, the serial
busy share and serial µs per commit, and every change to stage 1 is judged by
the last of those. Run it on tmpfs, with jemalloc preloaded and the two
builds alternating; on a full machine compare only runs from one session.

### Node allocation

The committer thread allocates almost every key-directory node: each batch
path-copies the nodes it changes, and the nodes they replace are freed on
whichever thread drops the last version pinning them, usually a reader. A
general-purpose allocator does not hand those frees back to the allocating
thread, so the committer keeps fetching fresh memory. Under jemalloc's
defaults this is mostly slab allocation: a 4 KiB inner node fills a one-page
slab on its own, and at 16 writers the allocator was 6.5% of the committer's
CPU, 2.4 points of it getting slabs. `NodePool`
(`docs/persistent_btree_design.md`, *Node pool*) recycles freed nodes
instead. The measurements below were taken with 4 KiB inner nodes; every
node has been 1 KiB since (`docs/persistent_btree_design.md`, *Node size,
revisited*).

`commit_probe`, tmpfs, `main` at 90e34d7, two rounds alternating, rounds
within 0.4%, against `main` on glibc's `malloc`:

| Allocator | Build | 16 writers | 48 writers | serial µs/commit (16 / 48) |
|---|---|---:|---:|---|
| glibc | without the pool | 16,144 | 19,750 | 55.1 / 48.5 |
| glibc | pool | +4.1% | +5.4% | 53.2 / 45.8 |
| jemalloc, defaults | without the pool | +3.4% | +4.9% | 54.2 / 46.0 |
| jemalloc, defaults | pool | +6.0% | +9.9% | 51.2 / 43.9 |
| jemalloc, `slab_sizes:1024-4096:32` | without the pool | +5.5% | +9.6% | 51.8 / 44.0 |

RSS within 30 MB in every row. Under jemalloc, 32-page slabs for the node
size classes recover what the pool does, and the two together add 0.2–0.3%
more: the allocator's share of the serial section is gone either way. glibc
has no such setting, and a packaged mariadbd (MariaDB 10.11 on Fedora 43)
links neither jemalloc nor tcmalloc, so the pool is what a default
deployment gets. With it, glibc stays 1–4% behind jemalloc: the rest of
jemalloc's lead is not node allocation.

Other jemalloc settings, without the pool, against its defaults at 16 / 48
writers: `tcache_nslots_small_max:800` +0.1% / +0.3%,
`tcache_gc_incr_bytes:1048576` 0.0% / −0.2%, `lg_tcache_flush_small_div:3`
−0.2% / +0.3%, `narenas:1` +0.3% / −0.3%, `bin_shards` 16 for the node
classes −0.3% / +0.2%, `percpu_arena` −1.7% / −1.0%. A thread cache ten
times the default (`tcache_nslots_small_min:2000`,
`tcache_gc_incr_bytes:8388608`, the MariaDB benchmarks' setting until the
pool) cost 7–10% on `commit_probe` and 5–9% on sysbench fast-profile
writes: the serial section stayed as fast, the threads around it slowed,
and RSS rose 12 MB per thread. The benchmarks now run jemalloc's defaults.

**The next node is prefetched.** A recycled node was last touched by the
thread that freed it, usually a reader on another core, and the committer
writes its header and entries, spread over most of its lines, so each node
it took cost it cache misses on memory it was about to overwrite.
`NodePool::take` asks for the 16 lines from the first byte of the node its
cache hands out next, in a writable state; they arrive while the caller
fills the node it just took. HammerDB TPROC-C through
`sql_layer_server` (48 warehouses, 16 users, interval sync, Ryzen 7 3700X), one binary with
the prefetch switched on and off pseudo-randomly every 256 commit groups,
8.0M commits, 33 nodes taken per commit:

| Per commit | Without | Effect of the prefetch |
|---|---:|---:|
| Key directory update | 25.2 µs | −2.06 ± 0.11 µs |
| Publish | 6.8 µs | +0.32 ± 0.02 µs |
| Commit section | 45.5 µs | −1.70 ± 0.34 µs |

Prefetching two or four takes ahead measured the same as one.

Sixteen lines do not always cover the node. glibc aligns a 1 KiB
allocation to 16 bytes, and its nodes start evenly at the four 16-byte
offsets of a line, so three in four reach into a 17th line with their last
16 to 48 bytes, which is not asked for. jemalloc places 1 KiB objects on
1,024-byte slots, and there 16 lines are the whole node. Asking for the 17th
line too, with a loop that starts at the line holding the node's first
byte, was dropped for its cost; its effect on TPROC-C was not measured. In
one binary with the prefetch on and off, five runs each, it made
`map_bench`'s single-threaded `BTree/PersistentSet` 6.1% to 6.5% slower,
against 1.3% to 2.0% for the fixed 16, and `Blind1024/PersistentSet/100000`
12.6% slower. Its count depends on the address, so the compiler keeps the
loop instead of unrolling it.

Where the taker already has the pool's nodes in its cache the prefetch is
only cost: `map_bench`'s single-threaded `BTree/PersistentSet` build is
1.3% to 2.0% slower with it (one binary, the prefetch on and off, five
alternating runs each). No `engine_bench` row moved in the same comparison.

### The serial section's own buffers

After the nodes, the section still allocated for every group: the entry list
the group appends, each slot's entries and offsets, the append's offsets, the
undo log of a plan checked in its descents, and a hash-map node plus a key
copy for every record placed but not yet written (the pending records a key
directory that reads its keys needs). A `perf` profile of a HammerDB TPROC-C
cell (16 users, 48 warehouses, 8 GiB buffer pool, glibc `malloc`, a 16-thread
host) put the allocator at 10.9% of the section's on-CPU samples: 4.1% for
the entry and offset vectors, 2.7% for the pending records, 1.1% inside
`apply_puts_checked`, 0.9% for the version chain at publish.

The section now keeps those buffers in `DB::commit_scratch_`, guarded by
`write_mu_`, and reuses their capacity from group to group:

- `prepare_write` appends a slot's entries straight to the group's list. A
  slot that then fails (its write-write check, the sequence limit, no file id
  left) takes them back out before it returns, so only applied slots reach
  the append (`SlotEntries` in `execute_slot`). Before, a slot's entries were
  copied to the list only on success; the guard keeps that rule in a
  destructor, so no failure path can skip it.
- The pending records are a vector sorted by `file_id << 32 | offset` whose
  keys borrow the plan's bytes. A group places them at rising offsets, so a
  put appends. The group's transient borrows the vector and gives it back
  emptied however the group ends, before its slots return to their writers:
  no record outlives the plan whose key it names.
- `apply_puts_checked` takes its undo log from the caller.

`execute_slots` empties every buffer before it releases `write_mu_`, since
each one holds views into the slots' plans, and frees any grown past
`Options::thread_scratch_bytes`, the bound a thread's record buffer already
keeps: a batch of a million writes does not leave its buffers behind.

Measured on HammerDB TPROC-C as above (`bcdboltp`, `AT_INTERVAL` 1,000 ms,
vacuum off), alternating with `main` in two rounds: alone, −2.6% and −4.7% µs
per commit and +2.4% and +3.2% NOPM, below the 3% bar in one round. With
validation and insert positions also moved out of the section (#754), leaving
it out costs 3.8 and 3.1 µs per commit of the 53.7 the three give together,
and NOPM 4.1 and 1.5 points, inside the 3.9% spread of the baselines. The
section's busy share falls as it gets cheaper, so past a few µs the saving
shows up as idle section time more than as commits.

## Commit delay

With every commit synced and the disk busy with `fdatasync` back to back,
throughput is commits per `fdatasync` × `fdatasync`s per second; the second
factor is the disk's. A flush covers the commits that finished stage 1
before it captured the head. The settle waits only for slots already inside
the write group, not for the clients the previous flush just released, which
are a round trip away from sending their next commit.

The leader hand-off gave `main` a delay by accident: its stage 1 drained
slowly enough that the settle often caught arrivals. The committer thread
drains it faster and removed the accident. On acid `oltp_insert` at 16
threads (SATA SSD), a `perf sched` timeline showed the next `fdatasync`
starting 258 µs after the previous one ended on the leader build and 45 µs
after on the committer build, with 10.0 against 9.1 commits per `fdatasync`
and 1,621 against 1,332 tps. A fixed 250 µs wait before each synced
`fdatasync` took the committer build from 8.2 to 15.4 commits per
`fdatasync` and from 1,310 to 2,320 tps, which confirmed the mechanism. A
fixed wait is not the answer: it charges every synced commit, a lone
writer's too, and the right length depends on the disk and the workload.

**The rule** (`CommitDelay`, in `flush_once` before the settle). A flush that
owes an `fdatasync` waits until as many synced commits have finished stage 1
since the last `fdatasync` returned as that `fdatasync` covered, or until
min(F, 2·R), whichever comes first:

- F, the running average of `fdatasync` time (weight 1/16). Waiting longer
  than one can never pay: a commit that misses this flush waits about F.
- R, the running average of a client's round trip: from a synced commit
  returning to the same thread's next synced commit on the same DB. Samples
  of F or longer are dropped: a client that slow is not worth waiting for,
  and one idle connection would otherwise hold the average up (48–62 ms
  unfiltered against 55–85 µs filtered, in the same runs).

Nothing is configured. A lone writer never waits (the last `fdatasync`
covered one commit), nor does anything before F and R are measured, an
unsynced flush, a barrier (`quiesce()` takes the role without `flush_once`),
or a single-threaded build. The wait spins with `yield`, like the settle. It
changes when an `fdatasync` starts and nothing else: a commit still returns
only once an `fdatasync` covering it has completed, so durability, ordering
and publication are unchanged, and the added wait is at most one F per
flush. `stats()` reports `commit_delay_waits`, `commit_delay_us` and the
current F and R.

**Measured** with the rule as an experiment build of the committer thread,
against `main`, every commit synced (sysbench acid, HammerDB acid; Ryzen 7
3700X, SATA SSD on No_COW btrfs, medians of the rounds run):

| Workload | 1 thread | 4 | 16 | 64 |
| --- | ---: | ---: | ---: | ---: |
| `oltp_insert` (2 rounds) | 0% | +94% | +22% | +31% |
| `oltp_write_only` (1 round) | −5% | +76% | +60% | +39% |
| `oltp_read_write` (3 rounds) | 0% | +65% | +38% | +9% |
| HammerDB TPROC-C, 16 users (1 round) | | | +101% | |

Commits per `fdatasync` roughly doubled (HammerDB 6.2 → 13.8) and p95
latency fell with it. In the fast profile (interval sync) and on tmpfs the
rule did not engage and throughput matched the committer build. On
`oltp_read_write` at 64 threads it waits to its bound every round (4–5 ms):
fewer clients than the last `fdatasync` covered come back in time.

The rule ships as measured. Three changes that could improve it each need
their own experiment against it: a round trip that does not assume one
thread per client (#333), stopping once arrivals stop (#334), and waiting
without spinning (#335).

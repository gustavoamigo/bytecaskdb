# Vacuum moves its keys in bounded steps: design

> **Status: built** (#337). The code is `vacuum_run_remap` in `bytecaskdb/db_vacuum.cpp`; the current behaviour is described in *Moving the keys in steps* in [`bytecask_design.md`](bytecask_design.md). The first two tables were measured on a prototype, *What it measures* on the code.

## The stall: one lock hold per compacted file

`DB::vacuum` copies a file's live records without holding writers up. It then moves the key directory's entries from the old file to the copy under one `WriteBarrier`: a `kd_get` and a `kd_put` per live key, both of which read records. Every writer waits for all of it.

Measured with 2.5M keys of 21 bytes with 270-byte values, 512 MiB files, buffer pool, release build, 4-core VM, one `sync=false` writer running throughout, about 800,000 live keys in the compacted file:

| Remap | Longest lock hold | Longest `put` during vacuum |
|---|---:|---:|
| Before | 1,574–1,741 ms | 1,585–1,919 ms |
| By location, in key order, one hold | 373 ms | 384 ms |
| **By location, in key order, 256 keys a step, pause between steps** | **0.6–3.3 ms** | **35–50 ms** |

The 35–50 ms puts come after the commit, while the old file is unlinked and shortly after. The old code has them too, and this design does not change them. The stepped rows leave out two runs in which the active file also filled up during vacuum: those show puts of 277 and 300 ms from the rotation (last section). In every stepped run the source had no live bytes left at the finish, with the writer overwriting keys in it.

A cheaper remap alone is not enough: it is 4× faster and still grows with the file.

## The remap in steps

Before the copy is renamed into place, vacuum checks its own scan (*The check before the remap*). The steps start once the copy is synced, renamed and has its hint file, and what the scan saw is durable (#245):

1. **Sort the mappings by key**, outside any lock and before the rename (0.3–0.4 s here). Neighbouring keys share a leaf, so a step copies few leaves: 119 µs for 256 keys, against 309 µs in file order.
2. **Begin.** Under `write_mu_`, register the copy in `files` and `file_stats` with no live bytes, and record its id in the state (`EngineState::vacuum_copy`).
3. **Step.** Under `write_mu_`, move up to 256 entries on the head with `kd_put_at`, which replaces an entry only if it still points at the old record, and reads nothing. Move the same bytes of `live_bytes` from the source to the copy. A key overwritten or deleted since the scan declines, and its bytes have already left the source.
4. **Pause** for as long as the step took, at least 50 µs. `std::mutex` is not fair: without a pause vacuum takes the lock again before a waiting writer wakes, and writers stall for the whole move (*What it measures*).
5. **Finish.** Under the write barrier, check that the source has no live bytes left (if it has, repeat the steps), remove it from the state and clear `vacuum_copy`. Then unlink it. This does not depend on the file's size (under 0.2 ms here, plus a flush when one is owed).

Steps build on the head as a commit group does (`advance_head`), so they do not wait for a flush. A barrier per step would cost an `fdatasync` per step under synced writes.

## Rules the steps rely on

- **Both files stay registered until the finish.** An entry at either location reads the same record, so readers and snapshots need no change.
- **The log has one copy of each entry.** The source holds everything the copy does, so `changes_since` and `create_manifest` skip the file named by `vacuum_copy`. Without this a follower would be sent entries twice.
- **A head that only moved entries is published.** `flush_pending` returns early when the head has no new sequence. It also compares `vacuum_copy`, which counts the keys moved, or the next barrier resets the head and drops the steps.
- **The state says when the source is empty, not vacuum's cursor.** A failed flush resets the head and can undo steps, and `resume()` can run between two steps without vacuum noticing. So the finish reads the source's `live_bytes`, and vacuum passes over the mappings again until it is zero; entries already moved decline. A pass that starts on a published state and moves nothing while live bytes remain throws and keeps both files.
- **A step does not raise `head_generation_`.** It changes no key and no sequence, so write paths and validations prepared earlier still hold. A plan that expects an entry at its old location falls back to the check by key, which already accepts a relocated record of the same sequence.

## The check before the remap

The scan runs on one immutable state, which also counts the source's live bytes. The two must agree. If the scan found fewer, the key directory cannot find keys that are in the file, and removing the file would lose them. Vacuum then throws before it renames the copy, so nothing has changed; the existing cleanup removes the copy, and a reopen rebuilds the key directory.

Tried on the code before #952, the check stops vacuum, and a reopen finds all 560 keys that vacuum otherwise lost. Over the whole of `bytecask_tests` it never fires.

It does not depend on the rest of this design.

## Failures partway through the remap

The mappings and both file ids live in a member guarded by `vacuum_mu_`, and one function does the steps and the finish. A first run and a retry are the same code.

| Failure | Outcome |
|---|---|
| Crash | The source and the complete copy are both on disk. Open already resolves this: it checks the copy against the source and deletes the copy |
| Engine degraded by a writer's I/O error, or `bad_alloc` in a step | `vacuum` throws. Both files stay registered, and the mappings are kept in memory. The next `vacuum` after `resume()` finishes the remap before it looks for other work, under the `retain_after` the copy was written with |
| The unlink of the source fails | `vacuum` throws. `vacuum_remap_` is already cleared and the source moves to `vacuum_pending_unlinks_` (excluding its copy's `vacuum_floor` until unlinked), so later `vacuum` calls retry the unlink without blocking other candidates |
| `close` | Waits for `vacuum`. After a remap left unfinished by a failure, both files stay on disk and the next open resolves them |
| `cancel` | Not checked during the remap: past its last check a vacuum runs to the end |

## Costs

- The remap takes longer in total: about 1.2 s with pauses against 1.6 s of stall before, plus the sort, all on the vacuum thread.
- Both files are on disk from the rename to the unlink, about 1 s of it spent writing the hint file. That does not grow: 3.0–3.2 s in two runs of the old code, 2.2–2.3 s in two runs of the prototype, which sorts before the rename.
- `EngineState` gains one field.

## What it measures

`engine_bench` has a case with one `sync = false` writer running during a vacuum, `ByteCaskDB/PutDuringVacuum`: 1M keys with 245-byte values, 450,000 of them live in the compacted file, no rotation. Two runs of three vacuums each, release build, 4-core VM:

| | Longest put during the vacuum | Vacuum |
|---|---:|---:|
| Before | 387–389 ms | 1,865–1,871 ms |
| Steps with a pause | 27–29 ms | 1,828–1,832 ms |

The longest puts left are outside the move. While the keys move:

| | Writers | Move | Puts completed | Longest put |
|---|---:|---:|---:|---:|
| Pause | 1 | 276–281 ms | 30,704–32,087 | 1.0 ms |
| No pause | 1 | 68–69 ms | 7–13 | 12–26 ms |
| Pause | 4 | 359–375 ms | 31,909–34,097 | 1.0–1.2 ms |
| No pause | 4 | 68 ms | 20–35 | 21–28 ms |

Without the pause the longest hold is the same 0.1 ms, and writers still get almost nothing done until the move is over. That grows with the file, which is what #337 is about.

HammerDB TPROC-C through the MariaDB plugin: 512 MiB files, 32 warehouses, 16 users, fast profile, 4 rounds of 5 minutes, Ryzen 7 3700X, SATA SSD (PR #953). Mean NOPM:

| Vacuum threshold | Files vacuumed | Before | After | |
|---|---:|---:|---:|---:|
| 0.5 | 19–21 | 207,892 | 223,147 | +7.3% |
| 0.9 | 2 | 237,524 | 236,494 | −0.4% (within the noise) |
| 0.5 against 0.9 | | −12.5% | −5.6% | |

One extra client updated a row of its own throughout. At 0.5, 17–21 of its updates per run took 400 ms or more before, about one per vacuumed file, and 0–2 after. #337 asked for 0.5 within a few percent of 0.9. The rest of the gap was not broken down; it includes the reads and writes of compacting about 20 files instead of 2.

The same test through the SQL layer, with 64 MiB files, on the same machine (4 rounds). At 0.9 vacuum removed no file:

| Vacuum threshold | Files vacuumed | Before | After | |
|---|---:|---:|---:|---:|
| 0.5 | 106–118 | 356,556 | 397,032 | +11.4% |
| 0.9, without round 1 | 0 | 412,745 | 411,412 | −0.3% |
| 0.5 against 0.9, without round 1 | | −13.3% | −3.7% | |

Round 1 is left out of the last two rows: its first cell, right after the data load, was 16% below the same cell later. With it, 0.5 is 9.9% below 0.9 before and 2.8% after. The spread of the 0.9 rounds after is 8.4%, so the last figure is rough.

`stats()` has `bytecask.vacuum_longest_hold_us`: the longest a step or the drop of the source has held writers out. It was 1–3 ms in most of those runs at 0.5, and 23–84 ms in 3 of 8. A step does no I/O; the drop waits for a flush in flight. In a probe with each `fdatasync` slowed by 50 ms the longest step took 0.9 ms and the longest drop 63 ms, so a sync in flight is the likely cause of the three; it was not traced on that machine.

## Alternatives rejected

- **Prepare the new tree outside the lock and swap it in.** The version chain derives a version only from the newest one, so a tree built beside concurrent writes cannot be published.
- **An indirection from the old file to the copy.** Constant commit time, but every read pays for the lookup, and the entries must still be moved later.

## Out of scope: rotation's stall

The same runs show a separate stall of about 340 ms when the active file fills up under `sync=false` writes, with or without vacuum: `commit_appended` syncs the full file inside the serial section. This confirms the unconfirmed observation in #337.

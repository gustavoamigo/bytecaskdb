# Vacuum's commit in bounded steps: design

> **Status: proposed** (#337). Nothing here is built. The numbers come from a throwaway prototype.

## The stall: one lock hold per compacted file

`DB::vacuum` copies a file's live records without holding writers up. It then moves the key directory's entries from the old file to the copy under one `WriteBarrier`: a `kd_get` and a `kd_put` per live key, both of which read records. Every writer waits for all of it.

Measured with 2.5M keys of 21 bytes with 270-byte values, 512 MiB files, buffer pool, release build, 4-core VM, one `sync=false` writer running throughout, about 800,000 live keys in the compacted file:

| Remap | Longest lock hold | Longest `put` during vacuum |
|---|---:|---:|
| Today | 1,574–1,741 ms | 1,585–1,919 ms |
| By location, in key order, one hold | 373 ms | 384 ms |
| **By location, in key order, 256 keys a step, pause between steps** | **0.6–3.3 ms** | **35–50 ms** |

The 35–50 ms puts come after the commit, while the old file is unlinked and shortly after. Today's code has them too, and this design does not change them. The stepped rows leave out two runs in which the active file also filled up during vacuum: those show puts of 277 and 300 ms from the rotation (last section). In every stepped run the source had no live bytes left at the finish, with the writer overwriting keys in it.

A cheaper remap alone is not enough: it is 4× faster and still grows with the file.

## The remap in steps

Before the copy is renamed into place, vacuum checks its own scan (*The check before the remap*). The steps start once the copy is synced, renamed and has its hint file, as today:

1. **Sort the mappings by key**, outside any lock and before the rename (0.3–0.4 s here). Neighbouring keys share a leaf, so a step copies few leaves: 119 µs for 256 keys, against 309 µs in file order.
2. **Begin.** Under `write_mu_`, register the copy in `files` and `file_stats` with no live bytes, and record its id in the state (`vacuum_copy_id`).
3. **Step.** Under `write_mu_`, move up to 256 entries on the head with `kd_put_at`, which replaces an entry only if it still points at the old record, and reads nothing. Move the same bytes of `live_bytes` from the source to the copy. A key overwritten or deleted since the scan declines, and its bytes have already left the source.
4. **Pause** for as long as the step took, at least 50 µs. `std::mutex` is not fair: without a pause vacuum can take the lock again before a waiting writer wakes. The prototype did not show whether this matters, so the pause goes if a benchmark finds no difference.
5. **Finish.** Under one `WriteBarrier`: make what the scan saw durable, as today (#245), check that the source has no live bytes left (if it has, repeat the steps), remove it from the state and clear `vacuum_copy_id`. Then unlink it. This does not depend on the file's size (under 0.2 ms here, plus the `fdatasync` when one is owed).

Steps build on the head as a commit group does (`advance_head`), so they do not wait for a flush. A barrier per step would cost an `fdatasync` per step under synced writes.

## Rules the steps rely on

- **Both files stay registered until the finish.** An entry at either location reads the same record, so readers and snapshots need no change.
- **The log has one copy of each entry.** The source holds everything the copy does, so `changes_since` and `create_manifest` skip the file named by `vacuum_copy_id`. Without this a follower would be sent entries twice.
- **A head that only moved entries is published.** `flush_pending` returns early when the head has no new sequence. It must also compare the key directory, or the next barrier resets the head and drops the steps.
- **The state says when the source is empty, not vacuum's cursor.** A failed flush resets the head and can undo steps, and `resume()` can run between two steps without vacuum noticing. So the finish reads the source's `live_bytes`, and vacuum passes over the mappings again until it is zero; entries already moved decline. A pass that moves nothing while live bytes remain throws and keeps both files.
- **A step does not raise `head_generation_`.** It changes no key and no sequence, so write paths and validations prepared earlier still hold. A plan that expects an entry at its old location falls back to the check by key, which already accepts a relocated record of the same sequence.

## The check before the remap

The scan runs on one immutable state, which also counts the source's live bytes. The two must agree. If the scan found fewer, the key directory cannot find keys that are in the file, and removing the file would lose them. Vacuum then throws before it renames the copy, so nothing has changed; the existing cleanup removes the copy, and a reopen rebuilds the key directory.

Tried on the code before #952, the check stops vacuum, and a reopen finds all 560 keys that vacuum otherwise lost. Over the whole of `bytecask_tests` it never fires.

It does not depend on the rest of this design and is the first commit.

## Failures partway through the remap

The mappings and both file ids live in a member guarded by `vacuum_mu_`, and one function does the steps and the finish. A first run and a retry are the same code.


| Failure | Outcome |
|---|---|
| Crash | The source and the complete copy are both on disk. Open already resolves this: it checks the copy against the source and deletes the copy |
| Engine degraded by a writer's I/O error, or `bad_alloc` in a step | `vacuum` throws. Both files stay registered, and the mappings are kept in memory. The next `vacuum` after `resume()` finishes the remap before it looks for other work |
| `close` | Waits for `vacuum`, as today. After a remap left unfinished by a failure, both files stay on disk and the next open resolves them |
| `cancel` | Not checked during the remap, as today: past its last check a vacuum runs to the end |

## Costs

- The remap takes longer in total: about 1.2 s with pauses against 1.6 s of stall today, plus the sort, all on the vacuum thread.
- Both files are on disk from the rename to the unlink, about 1 s of it spent writing the hint file. That does not grow: 3.0–3.2 s in two runs of today's code, 2.2–2.3 s in two runs of the prototype, which sorts before the rename.
- `EngineState` gains one field.

## Tests

- **Model:** concurrent puts, deletes, range deletes and conditional plans against a small step size. Values, `file_stats` and reopen checked.
- **Readers of the log:** `changes_since` and `create_manifest` taken between steps return each entry once.
- **Failures:** a flush failure, a degrade and each allocation failure in every phase, then `resume()`, `vacuum()` and reopen. A kill between steps.
- **No lost steps:** barriers (`set_mode`, `ingest`, a rotation) between steps on an otherwise idle database.
- **The check before the remap:** a source holding keys the key directory cannot find is kept.
- **Mutations:** the early return in `flush_pending` restored, the copy not skipped by each log reader, the `live_bytes` test at the finish removed, the check before the remap removed.
- TSan over writers, readers and vacuum.

## Measuring it

- `stats()` gains `bytecask.vacuum_longest_hold_us`: the longest vacuum has held writers out.
- `engine_bench` gains a case with a writer running during vacuum, before and after.
- The acceptance test in #337 is HammerDB TPROC-C at 512 MiB files and threshold 0.5, within a few percent of threshold 0.9. It needs the benchmark machine.

## Alternatives rejected

- **Prepare the new tree outside the lock and swap it in.** The version chain derives a version only from the newest one, so a tree built beside concurrent writes cannot be published.
- **An indirection from the old file to the copy.** Constant commit time, but every read pays for the lookup, and the entries must still be moved later.

## Out of scope: rotation's stall

The same runs show a separate stall of about 340 ms when the active file fills up under `sync=false` writes, with or without vacuum: `commit_appended` syncs the full file inside the serial section. This confirms the unconfirmed observation in #337.

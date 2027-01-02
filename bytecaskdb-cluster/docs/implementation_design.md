# How the cluster package is built

`cluster_design.md` says what nodes do and why it is safe. This document says
how the code is divided, which thread holds which lock, and what the bytes of a
message are. Of the layers below the messages and the record exist so far, and of
the protocol core terms, promises, promotion, pulls, the committed position and
the rewind of a fork.

## Layers: messages, record, protocol core, and node shell

| Layer | Files | Knows | Does not know |
|---|---|---|---|
| Messages | `src/wire.h`, `src/wire.cpp` | The bytes of every request and reply | Terms, roles, the engine's state |
| Record | `src/term_record.h`, `src/recovery.h`; `src/store_record.h` writes it for a stopped cluster | The changes of `TermRecord`, how logs rank by it, and which log a recovery takes | What a majority has reached, the engine |
| Protocol core | `src/core.h`, `src/core.cpp` | Everything in *What a node keeps in memory* | Clocks, threads, files, sockets, `DB` |
| Node shell | `src/node.cpp` | The `DB`, `Transport`, `TermStore`, threads, locks | Why a step is allowed |

The public header is `include/bytecask_cluster.hpp`. It is C++20 and includes
`bytecask.hpp` and nothing else of the engine. So does the code behind it.

**Every decision is in the core.** The shell reads a position, runs a plan or
sends a message because the core told it to, and hands the result back. If a rule
of `cluster_design.md` can be broken by changing the shell's order of steps, the
rule is one of those under *Locks*, and it is listed there.

**A change of the record is a function** from the record as read to the one to swap
in, or to why there is none. It checks what the record shows: the term, the
leader, and its marker. What a majority holds is for the caller to check, which is
the core for the leader and the controller for an election. After a swap is
settled, the same function on the record read again says `Done` if the change is
in it, as long as the record is in that term. Raise has no such answer: it is
recognised by the term.

**Recovery is decided without I/O too.** `decide_recovery()` takes the reports of
`recover inspect` and the operator's answers, and returns what to write and whom to
start, or why not. Writing the record of a stopped cluster is `src/store_record.h`.
Besides it only the shell and the controller call `TermStore`.

## The protocol core: events in, actions out

The core is one class with no virtual calls. Each event is a method. It takes
the time as an argument and returns the actions to take:

| Event | From |
|---|---|
| A request, with the sender's id and a number for its reply | `handle()` |
| A reply, or that there will be none | `Transport` |
| The record as read, or the answer of a swap | `TermStore` |
| What the engine did: a plan applied or refused, a slice ingested, the mode set, a failure | The shell |
| A position is shown | The shell |
| A call of the application, and its timeout or stop | `commit()`, `wait()`, `catch_up()`, … |
| The time, when the core's next deadline is reached | The timer |

| Action | Done by the shell |
|---|---|
| Send a request to a node | `Transport` |
| Answer the request, or the application's call, with this number | The parked `reply`, or the waiting thread |
| Read or swap the record | `TermStore`, one call at a time |
| Apply a plan, ingest a slice, read a slice, set the mode, resume | The engine |
| Read the position, its marker and the marker list | The engine, by rule 1 below |
| Stop the vacuums, rewind, copy, swap the directory | The follower thread |
| Show a position | Moves the committed snapshot |

- **The core knows in which term it asked for an action.** A result of an older
  term changes no answer, but for what `cluster_design.md` says of a write that
  was applied. **It always counts as ended**, whatever it was: a promotion waits
  until every plan and `ingest()` of an earlier term has come back, also one that
  was refused or threw.
- **One change of the engine's mode at a time.** The core asks for the next one
  only when the last has come back, also one of an older term, and keeps the mode
  that it left. Two workers could otherwise run `Leader` of an old term after
  `Follower` of the new one. A `Follower` that waits is never left out because a
  `Leader` follows: the engine would go on without a new marker.
- **Random numbers come from the shell** (session ids, nonces), as the time does.
  The core is then a function of its events: a simulation that gives the same
  events gets the same run. A `reply_token` is a counter: a leader that has been
  restarted does not lead in the same term.
- **A reply to a pull is used in two steps.** That it is accepted shows that the
  node's log is the start of the leader's, so what the reply says to be committed
  is shown at once, as far as the log goes. The rest follows when its slice is in
  the log.
- **What vacuum may have dropped is known exactly only until the node is opened
  again.** From then on `vacuum_floor()` stands for it, which is the committed
  position of the last vacuum and so may be higher. A leader that was restarted
  since can for that reason answer `can_serve = false` to a node whose fork began
  below it, and that node is copied though a rewind would do.
- **The simulation uses this core, not a copy.** It runs several cores and real
  databases on one thread, with a seed that chooses the order, the losses and the
  crashes, and checks that what is shown anywhere is one history, never goes back,
  is held by a majority and is in every leader's log (`tests/core_simulation.h`).
  A crash there closes the database cleanly: what a power cut leaves behind is for
  the engine's own tests. To run more seeds:
  `CLUSTER_SEED=1 CLUSTER_SEEDS=1000 xmake run cluster_tests "Cluster simulation*"`.

## Locks and threads of a node

Three locks, always taken in this order, and none twice by one thread. If the
core returns an action under a shared hold of the state lock, and the action
needs that too, it is done under the same hold, or handed to the thread below
whose work it is, which takes its own. One that needs the lock exclusively is
done after the hold is released. No lock is held during a call to `Transport`, to
`TermStore`, or to the application's `reply`.

1. **The state lock** is the one of *Following in a term*. It guards which `DB`
   is open. What uses the `DB` for the cluster holds it shared, but for vacuum,
   which takes the `DB` under it and lets go before it works. Only a rewind, a
   directory swap, the first open and `close()` hold it exclusively. All but the
   first open stop the vacuums before. A rewind and a swap then only try for the
   lock: if it is taken they come back later, so that nobody queues behind them.
   `close()` waits for it, once no new work is taken.
2. **The core lock** guards the core, and so the term. It is the term lock of
   `cluster_design.md`. It is held for one event, which does no I/O.
3. **The snapshot lock** guards the committed snapshot. It is held to compare it
   and replace or copy it, and never together with the core lock.

The rules that depend on the shell's order of steps:

1. A position, its marker and the marker list, without markers above the
   position, are read under one shared hold of the state lock, and go to the
   core within that hold. The core compares the term there.
2. The position of a promise is read after the core has adopted the term.
3. An action that changes the engine's mode has returned before the core is
   told. A promise waits for that.
4. A plan's position goes to the core before its reply is sent.
5. The committed snapshot never goes back, whichever thread comes last, and a
   snapshot of a directory that is no longer open never replaces one. It is
   changed under a shared hold of the state lock and, within it, the snapshot
   lock, after comparing both. At the same sequence, one of the open `DB`
   replaces one of a closed `DB`: after a rewind or a swap the core asks for the
   committed position to be shown, also if it is the one shown already. The core counts a
   position as shown, and ends a `wait()` or answers `here = true` for it, only
   after the shell has told it so.

Threads:

- **The application's threads.** `commit()` on the leader calls `apply_batch` on
  the caller's thread, so concurrent callers share an `fdatasync` as they do
  without a cluster. On another node the caller sends its plan and waits.
- **Workers** run what a request needs from the engine: the plans of other nodes,
  and the slices that answer pulls. Several run at once, so plans of other nodes
  share an `fdatasync` too. They also set the mode, for a promotion or a step
  down, and call every `reply`. `handle()` decodes the request, gives it to the
  core and returns, and a stop of the request is handed to a worker too. **No
  worker waits for another node**: what waits for one is parked in the core.
- **One follower thread** pulls, ingests, resumes a failed engine, and rewinds or
  copies. It sends its pulls with `call_async` and waits for the reply or a new
  term, whichever is first. A pull to a dead leader then does not keep the new
  one waiting.
- **One record thread** makes all calls to the `TermStore`.
- **One timer thread** waits for the core's next deadline.

**Only `OPEN`, `COMMIT`, `SETTLE` and `CATCH_UP` count towards
`max_pending_handles`.** Commits that wait for a majority may fill it, and the
other requests are what completes them or chooses the next leader: a forked node,
for one, completes nothing until its `REWIND_INFO` is answered. Of the others, one
of each kind may wait for each sender. A later one that is taken ends the one
before, which is answered with no bytes. One that is refused at once ends nothing.

**A leader runs one round of `CONFIRM` at a time.** All questions that came before
it began share it, and those that come meanwhile share the next. A question takes
its end of the log before its round begins. A round ends with a majority, when the
node stops leading the term, or after `poll_interval`, which is also the timeout
of its calls and has to be longer than a round trip. Its unanswered questions join
the next. So a later `CONFIRM` never ends one that is
still of use, and one lost reply does not hold up the rest.

## Message envelope: version, kind, term, checksum

A message is the whole byte string that `Transport` carries, so it holds no
length. Integers are little-endian, as in a data file.

```
request   [version: u8 = 1][kind: u8][term: u64][body][crc32c: u32]
reply     [version: u8 = 1][kind: u8][term: u64][status: u8][body][crc32c: u32]
rejection [0: u8][reason: u8][oldest: u8][newest: u8][crc32c: u32]
```

- **Two things are the same in every version:** the first byte is the version,
  and the last four are the CRC-32C of all bytes before them. So is the
  rejection, which any node can read. It answers a request of a version the node
  does not speak, and one that it cannot decode, and names the versions it does
  speak.
- **The checksum is for what `Transport` does not catch.** A follower writes the
  entries of a slice with checksums of its own, so a byte changed on the way
  would look sound on its disk.
- **A status is 0 and a body, or the reason of a refusal** and no body. **A
  refusal says that nothing was done for this request, and nothing will be.** So
  does a rejection. For a `COMMIT` that means `NotApplied`. A node that cannot say so sends no
  bytes, which its peer treats as a lost reply, and settles.

| Refusal | Meaning |
|---|---|
| 1 `HigherTerm` | The receiver has met a higher term: the one in the reply |
| 2 `NotLeading` | The receiver does not lead this term, or its marker is not registered |
| 3 `NotMember` | The sender of a `PULL`, `REWIND_INFO`, `OPEN`, `COMMIT` or `CATCH_UP` is not in `members`, and is not being added. The others are not checked: the controller is no member, and a node may not know yet that the leader is one |
| 4 `NoData` | The receiver has no complete database |
| 5 `NotReady` | It cannot answer now: too much waits, its engine is degraded, the record is away, or it is closing |
| 6 `NoSession` | A `COMMIT`, `SETTLE` or `CATCH_UP` names a session that is unknown or has ended |
| 7 `BadTarget` | `DRAIN_FOR_HANDOVER` names a node that is not in `members`, or was removed meanwhile. The leader takes plans again before it says so |

**Only `NoSession` makes a node replace its session**, and only if that is still
the session the request named. A `NotApplied` or `Unknown` in the body is an answer
of a session that goes on: to replace it would end the requests of other threads.

**A refused `SETTLE` says nothing of the plan**, which stays `Unknown`. Whether the
request is settled, so that `catch_up()` may go on, is another matter:

- It is settled by an outcome in the body, also `Unknown`, and by `NoSession`,
  `NotLeading` and `HigherTerm`: the session has ended, or refuses a late copy.
- It is not settled by `NotReady`, `NoData`, a rejection or a lost reply. The session may
  still be open, and the plan may still arrive and be applied. `catch_up()` asks
  the leader of the present term again until its timeout. A new leader does not
  know the session and answers `NoSession`, which settles it. To go on would let it succeed, and a read then miss a
  write that comes later.

The reasons of a rejection are 1, a version that is not spoken, and 2, bytes that
cannot be decoded.

## Message bodies

`bytes` and lists start with a `u32`: the length, or the number of elements. A
`bool` is one byte, 0 or 1. `x?` is a `bool`, and then `x` if it is 1. An
enumeration is one byte. A choice is one byte, and then the fields of that case.
A `Position` is `[sequence: u64][since_sequence: u64][id: u64]`, and a marker its
last two.

| Kind | Request | Reply |
|---|---|---|
| 1 `PROMISE` | | `can_lead: bool, durable_sequence: u64, markers` |
| 2 `CONFIRM` | `nonce: u64` | `nonce: u64` |
| 3 `PULL` | `at: Position, max_bytes: u64, last_committed: u64, last_vacuum_bound: u64, echo_token: u64, max_key_bytes: u32, max_value_bytes: u32, max_plan_bytes: u64` | accepted: `committed: u64, vacuum_bound: u64, leader_marker_sequence: u64, reply_token: u64, slice`; or not: 0 `Forked`, 1 `CopyNeeded`, 2 `LimitsTooLow` |
| 4 `REWIND_INFO` | `durable_sequence: u64, markers` | `common: Position, can_serve: bool` |
| 5 `OPEN` | `session: u64, replaces: u64?` | opened; or `current: u64`, the session to name |
| 6 `COMMIT` | `session: u64, request: u64, ack, plan: bytes` | outcome |
| 7 `SETTLE` | `session: u64, request: u64` | outcome |
| 8 `CATCH_UP` | `session: u64` | `at: Position` |
| 9 `DRAIN_FOR_HANDOVER` | `target: bytes` | `drain_ttl_ms: u64` |

- Where a reply or a body has two cases, the one named first is 0.
- `ack` is 0 `Caller` or 1 `Majority`.
- An outcome is `Outcome` and `at: Position?`. `Outcome` is 0 `Committed`, 1
  `Conflict`, 2 `TooOld`, 3 `NotApplied`, 4 `Unknown`. `Committed`, `Conflict` and
  `TooOld` have an `at`, `NotApplied` has none, and `Unknown` may have one.
  Anything else is malformed.
- The term of `PROMISE` is the one in the envelope. A node with no data refuses.
- The messages of a directory copy are not here yet. They come with the copy.
- `status()`, `add_member()` and `remove_member()` have no message. The
  application offers them to the controller, as it does `/health`.

**A plan** is its base, its writes in order, its guards in key order, and its
range guards in order:

```
[base: (read_sequence: u64, marker)?]
[writes: u32]       [kind: u8][key: bytes][value: bytes]   Put 0
                    [kind: u8][key: bytes]                 Del 1
                    [kind: u8][from: bytes][to: bytes]     RangeDel 2
[guards: u32]       [kind: u8][key: bytes]                 Present 0, Absent 1, Unchanged 2
[range guards: u32] [from: bytes][to: bytes]
```

`max_plan_bytes` and `max_uncommitted_bytes` count these bytes, on the leader's
own plans too. The sender compares them before it sends, and the leader before it
decodes. `encoded_size` counts them without encoding. Decoded, a plan takes more:
over 20 times as much for one made only of deletes of very short keys, and over
30 for a moment while it is decoded.

**A slice** is its header, `from_sequence: u64` and the marker there, and then
`bytes`: the entries, one after another, as
`[sequence: u64][type: u8][key: bytes][value: bytes]`. `type` is the engine's
`EntryType`.

**One byte string for each message.** A decoder refuses what an encoder would not
write: bytes left over, a `bool` of 2, an unknown kind, guards out of order, a
guard twice, a list of markers that does not ascend or goes above the
`durable_sequence` beside it. So decoding and encoding again gives the same bytes, which the tests
and the fuzzer check. A length is compared with the bytes that are left before
anything is allocated.

**What decoding does not check** belongs to others: the leader rebuilds a plan
through `WritePlan` with its own limits, and `ingest` checks a slice.

**A new version** is needed for any change to these bytes once a release has
them. `wire.cpp` then decodes both, and a reply is written in the version of its
request.

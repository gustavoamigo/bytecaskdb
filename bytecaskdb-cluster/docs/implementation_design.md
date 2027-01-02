# How the cluster package is built

`cluster_design.md` says what nodes do and why it is safe. This document says
how the code is divided, what it is built with, which thread holds which lock,
and what a message means. Of the layers below the messages and the record exist
so far, and of the protocol core terms, promises, promotion, pulls, the committed
position and the rewind of a fork. The owner approved this plan on 2027-01-02 (#981).

## Layers: messages, record, protocol core, and node shell

| Layer | Files | Knows | Does not know |
|---|---|---|---|
| Messages | `proto/cluster.proto`, `src/wire.cppm` | Every request and reply, and their bytes | Terms, roles, the engine's state |
| Record | `src/term_record.cppm`, `src/recovery.cppm`; `src/store_record.cppm` writes it for a stopped cluster | The changes of `TermRecord`, how logs rank by it, and which log a recovery takes | What a majority has reached, the engine |
| Protocol core | `src/core.cppm` | Everything in *What a node keeps in memory* | Clocks, threads, files, sockets, `DB` |
| Node shell | `src/node.cppm` | The `DB`, `Transport`, `TermStore`, threads, locks | Why a step is allowed |
| gRPC transport | a build target of its own | gRPC, TLS, addresses | What a message says |
| Kubernetes store | a build target of its own | The Kubernetes API | What the record is for |

The code is C++23 modules named `bytecask.cluster.<name>`, as the SQL layer's is.
The public header, `include/bytecask_cluster.hpp`, is C++20 without modules, for
applications that build that way. It includes `bytecask.hpp` and nothing else of
the engine, and the code behind it uses the engine through that header alone.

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
start, or why not. Writing the record of a stopped cluster is `src/store_record.cppm`.
Besides it only the shell and the controller call `TermStore`.

## Libraries: Protocol Buffers and gRPC

| For | Used | Instead of | Because |
|---|---|---|---|
| Messages | Protocol Buffers | A format written by hand | A schema lets nodes of two releases talk to each other without code for both, and other languages can use it |
| | | FlatBuffers | It is faster, but gRPC is built around Protocol Buffers and brings most of it along |
| Calls between nodes | gRPC | libuv, which the SQL server uses because it speaks the PostgreSQL protocol | Connections, many calls at once on each, deadlines, and TLS that identifies both sides would be ours to write |
| The term record | A Kubernetes object | etcd of our own | The Kubernetes API has the conditional write that the record needs. A store for etcd can be added for clusters outside Kubernetes |

- **Neither library is in the public header.** But a program can hold only one
  version of Protocol Buffers, so an application that uses it has to build with
  ours.
- **The protocol core and its tests build without gRPC**, which takes about 20
  minutes to compile. They need Protocol Buffers.
- gRPC's own retries are switched off: a request arrives at most once. Copies of a
  directory go over a connection of their own, so that they do not hold up commits.
  TLS is on unless the operator turns it off, for a network that does it already.
- Measured on one machine, gRPC adds about 0.1 ms to a round trip. Slices of small
  entries are its weak spot, at about 1.6 million entries a second with TLS. That is
  measured again with the real follower, before the schema of a slice is final.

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
| Show a position | The newest kept snapshot at or below it, before the core lock is released |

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

Two locks, always taken in this order, and none twice by one thread. If the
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
   `cluster_design.md`. It is held for one event, which does no I/O. It also guards
   the snapshots that are kept until they may be shown, and the one that is shown.

**Readers take neither.** `snapshot()` reads a shared pointer to the snapshot that
is shown, atomically, as the engine's readers read its state. To show a position is
the one action that is done within the event that returned it, and the core is told
at once which position is shown. So the pointer changes in the order in which the
core decides. The snapshots that are no longer needed are released after the lock:
to drop 1,000 at once took 29 ms.

The rules that depend on the shell's order of steps:

1. A position, its marker and the marker list, without markers above the
   position, are read under one shared hold of the state lock, and go to the
   core within that hold. The core compares the term there.
2. The position of a promise is read after the core has adopted the term.
3. An action that changes the engine's mode has returned before the core is
   told. A promise waits for that.
4. A plan's position goes to the core before its reply is sent.
5. A snapshot goes to those that are kept within the shared hold of the state lock
   under which it was taken. A rewind or a swap discards all of them, in its
   exclusive hold and under the core lock, before it opens the new directory. So a
   snapshot of a directory that is no longer open is never shown anew.
6. The snapshot that is shown never goes back. The core asks for a position to be
   shown only if it is above the one shown, or is the same after a rewind or a swap:
   then a snapshot of the open `DB` replaces one of the closed `DB`. The core ends a
   `wait()`, or answers `here = true`, for a position only once it is shown.
7. The core adopts a term only within a shared hold of the state lock, so never
   during a rewind or a swap. Any message and any record can bring a higher term.
   The shell therefore gives each to the core within such a hold, and keeps those
   that come during a rewind or a swap until it is over. `handle()` only tries for
   the lock, and returns.
8. A rewind asks the core again, within its exclusive hold and before it closes
   the `DB`, whether the term is still the one in which the leader named the
   position. If not, it does nothing. A swap asks whether its copy is still wanted.
9. To give up a copy, and to mark it ready, exclude each other. The check that it is
   not given up, the rename and the `fsync` after it are one step to the follower
   thread, and to all that give up a copy before they do anything else: `ingest()`,
   `resume()` and a promotion.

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

## Messages: the schema, refusals, and the checksum

`proto/cluster.proto` is the schema. `src/wire.cppm` is the only code that uses what
is generated from it. It gives the rest of the package types of its own, in which a
reply is either the answer to its request or a refusal, and a plan is a `WritePlan`.

`Transport` carries bytes: one `Request` there and one `Reply` back. With gRPC it is
the one call of the service `Node`.

- **Both start with the sender's term.** Only a rejection has none.
- **The last field is the CRC-32C of all bytes before it.** A follower writes the
  entries of a slice with checksums of its own, so a byte changed on the way
  would look sound on its disk. TLS catches that too, but it can be turned off. The
  checksum is a field of the schema, so any Protocol Buffers library can read a
  message. To write one, encode the message without the field, and append the field.
- **A reply is an answer, a refusal, or a rejection.** A rejection answers a request
  that the receiver cannot read: `UNSUPPORTED` if a later release may have written it,
  and `MALFORMED` otherwise. **A refusal says that nothing was done for this request,
  and nothing will be.** So does a rejection. For a `COMMIT` that means `NotApplied`. A
  node that cannot say so sends no bytes, which its peer treats as a lost reply, and
  settles.

| Refusal | Meaning |
|---|---|
| `HigherTerm` | The receiver has met a higher term: the one in the reply |
| `NotLeading` | The receiver does not lead this term, or its marker is not registered |
| `NotMember` | The sender of a `PULL`, `REWIND_INFO`, `OPEN`, `COMMIT` or `CATCH_UP` is not in `members`, and is not being added. The others are not checked: the controller is no member, and a node may not know yet that the leader is one |
| `NoData` | The receiver has no complete database |
| `NotReady` | It cannot answer now: too much waits, its engine is degraded, the record is away, or it is closing |
| `NoSession` | A `COMMIT`, `SETTLE` or `CATCH_UP` names a session that is unknown or has ended |
| `BadTarget` | `DRAIN_FOR_HANDOVER` names a node that is not in `members`, or was removed meanwhile. The leader takes plans again before it says so |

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

## What the schema does not say

- **A new field is one that an old node may pass over.** It reads the message as if
  the field were not there. What an old node must not pass over is a new kind of
  request or a new value of an enumeration, which it rejects as `UNSUPPORTED`. Field
  numbers are never used again. `wire_test.cpp` keeps the bytes of every released
  message, and reads them.
- **A plan and a slice are the exception: an unknown field in one is an error.** To
  leave out part of a plan would commit something else than the application asked
  for.
- **What a decoder also refuses:** a message field that is missing where the schema
  does not call it optional, an outcome whose position does not fit it, guards out of
  order, a guard twice, a guard that needs a base in a plan without one, and a list
  of markers that does not ascend or goes above the `durable_sequence` beside it.
  `Committed`, `Conflict` and `TooOld` have a position, `NotApplied` has none, and
  `Unknown` may have one. An answer with two cases names the one it is.
- **What decoding does not check** belongs to others: the leader rebuilds a plan
  through `WritePlan` with its own limits, and `ingest` checks a slice.
- **A plan is encoded on its own**, and a `COMMIT` carries the bytes.
  `max_plan_bytes` and `max_uncommitted_bytes` count them, on the leader's own plans
  too. The sender compares them before it sends, and the leader before it decodes.
  Decoded, a plan takes more memory than that, many times as much if its keys are
  very short.
- **The size of a message is checked before it is decoded**, by `handle()` and in
  gRPC's own limits, because a decoded message can take many times its size. A
  `COMMIT` may be `max_plan_bytes` and 1 KiB long, any other request 1 MiB. A reply
  to a `PULL` has no such limit: a single commit can be larger than `max_bytes`, and
  the leader is trusted with everything the follower writes. gRPC's own default,
  4 MiB, would be below `max_plan_bytes`, so the transport has to set it.
- **No message is over 2 GiB**, which is as much as Protocol Buffers writes. A
  commit takes up to four times the bytes of its plan in a slice, where each entry
  has its sequence: a delete of an empty key is 4 bytes in a plan and up to 15 in
  a slice. `max_plan_bytes` is therefore at most 256 MiB, and `Node::open()`
  refuses more: a larger plan could commit on the leader and never reach a
  follower.
- The term of `PROMISE` is the one in the request. A node with no data refuses.
- The messages of a directory copy are not here yet. They come with the copy.
- `status()`, `add_member()` and `remove_member()` have no message. The
  application offers them to the controller, as it does `/health`.

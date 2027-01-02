# How the cluster package is built

`cluster_design.md` says what nodes do and why it is safe. This document says
how the code is divided, which thread holds which lock, and what the bytes of a
message are.

## Layers: messages, protocol core, and node shell

| Layer | Files | Knows | Does not know |
|---|---|---|---|
| Messages | `src/wire.h`, `src/wire.cpp` | The bytes of every request and reply | Terms, roles, the engine's state |
| Protocol core | `src/core.h`, `src/core.cpp` | Everything in *What a node keeps in memory* | Clocks, threads, files, sockets, `DB` |
| Node shell | `src/node.cpp` | The `DB`, `Transport`, `TermStore`, threads, locks | Why a step is allowed |

The public header is `include/bytecask_cluster.hpp`. It is C++20 and includes
`bytecask.hpp` and nothing else of the engine. So does the code behind it.

**Every decision is in the core.** The shell reads a position, runs a plan or
sends a message because the core told it to, and hands the result back. If a rule
of `cluster_design.md` can be broken by changing the shell's order of steps, the
rule is one of the four under *Locks*, and it is listed there.

## The protocol core: events in, actions out

The core is one class with no virtual calls. Each event is a method. It takes
the time as an argument and returns the actions to take:

| Event | From |
|---|---|
| A request, with the sender's id and a number for its reply | `handle()` |
| A reply, or that there will be none | `Transport` |
| The record as read, or the answer of a swap | `TermStore` |
| What the engine did: a plan applied or refused, a slice ingested, the mode set, a failure | The shell |
| A call of the application, and its timeout or stop | `commit()`, `wait()`, `catch_up()`, … |
| The time, when the core's next deadline is reached | The timer |

| Action | Done by the shell |
|---|---|
| Send a request to a node | `Transport` |
| Answer the request, or the application's call, with this number | The parked `reply`, or the waiting thread |
| Read or swap the record | `TermStore`, one call at a time |
| Apply a plan, ingest a slice, read a slice, set the mode, resume | The engine |
| Show a position | Moves the committed snapshot |

- **An action names the term it was given in**, and its result comes back with
  that term. The core drops the result of an older term, but for what
  `cluster_design.md` says of a write that was applied.
- **Random numbers come from the shell** (session ids, nonces, tokens), as the
  time does. The core is then a function of its events: a simulation that gives
  the same events gets the same run.
- **The simulation uses this core, not a copy.** It runs several cores and real
  databases on one thread, with a seed that chooses the order, the losses and the
  crashes, and checks the rows of `CONTRACT.md` that the models prove.

## Locks and threads of a node

Two locks, always taken in this order. No lock is held during a call to
`Transport`, to `TermStore`, or to the application's `reply`.

1. **The state lock** is the one of *Following in a term*. It guards which `DB`
   is open. Everything that uses the `DB` for the cluster holds it shared; only a
   rewind and a directory swap hold it exclusively.
2. **The core lock** guards the core, and so the term. It is the term lock of
   `cluster_design.md`. It is held for one event, which does no I/O.

The rules that depend on the shell's order of steps:

1. A position, its marker and the marker list are read under one shared hold of
   the state lock, and go to the core within that hold. The core compares the
   term there.
2. The position of a promise is read after the core has adopted the term.
3. An action that changes the engine's mode has returned before the core is told.
   A promise waits for that.
4. A plan's position goes to the core before its reply is sent.

Threads:

- **The application's threads.** `commit()` on the leader calls `apply_batch` on
  the caller's thread, so concurrent callers share an `fdatasync` as they do
  without a cluster. On another node the caller sends its plan and waits.
- **Workers** run what a request needs from the engine: the plans of other nodes,
  and the slices that answer pulls. Several run at once, so plans of other nodes
  share an `fdatasync` too. `handle()` decodes the request, gives it to the core
  and returns.
- **One follower thread** pulls, ingests, and rewinds or copies.
- **One record thread** makes all calls to the `TermStore`.
- **One timer thread** waits for the core's next deadline.

**A waiting pull does not count towards `max_pending_handles`.** Commits that
wait for a majority may fill it, and only pulls can end that wait. One pull for
each node may wait: a second one from the same node ends the first, which is
answered with no bytes.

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
  refusal says that nothing was done for the request, and nothing will be.** For
  a plan that means `NotApplied`. A node that cannot say so sends no bytes, which
  its peer treats as a lost reply, and settles.

| Refusal | Meaning |
|---|---|
| `HigherTerm` | The receiver has met a higher term: the one in the reply |
| `NotLeading` | The receiver does not lead this term, or its marker is not registered |
| `NotMember` | The sender is not in `members`, and is not being added |
| `NoData` | The receiver has no complete database |
| `NotReady` | It cannot answer now: too much waits, the record is away, or it is closing |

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
| 3 `PULL` | `at: Position, max_bytes: u64, last_committed: u64, last_vacuum_bound: u64, echo_token: u64, max_key_bytes: u32, max_value_bytes: u32, max_plan_bytes: u64` | accepted: `committed: u64, vacuum_bound: u64, leader_marker_sequence: u64, reply_token: u64, slice`; or not: `Forked`, `CopyNeeded`, `LimitsTooLow` |
| 4 `REWIND_INFO` | `durable_sequence: u64, markers` | `common: Position, can_serve: bool` |
| 5 `OPEN` | `session: u64, replaces: u64?` | opened; or `current: u64`, the session to name |
| 6 `COMMIT` | `session: u64, request: u64, ack, plan: bytes` | outcome |
| 7 `SETTLE` | `session: u64, request: u64` | outcome |
| 8 `CATCH_UP` | `session: u64` | `at: Position` |
| 9 `DRAIN_FOR_HANDOVER` | `target: bytes` | `drain_ttl_ms: u64` |

- An outcome is `Outcome` and `at: Position?`. `Committed`, `Conflict` and
  `TooOld` have an `at`, `NotApplied` has none, and `Unknown` may have one.
  Anything else is malformed.
- The term of `PROMISE` is the one in the envelope. A node with no data refuses.
- The messages of a directory copy are not here yet. They come with the copy.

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

`max_plan_bytes` and `max_uncommitted_bytes` count these bytes.

**A slice** is its header, `from_sequence: u64` and the marker there, and then
`bytes`: the entries, one after another, as
`[sequence: u64][type: u8][key: bytes][value: bytes]`. `type` is the engine's
`EntryType`.

**One byte string for each message.** A decoder refuses what an encoder would not
write: bytes left over, a `bool` of 2, an unknown kind, guards out of order, a
guard twice. So decoding and encoding again gives the same bytes, which the tests
and the fuzzer check. A length is compared with the bytes that are left before
anything is allocated.

**What decoding does not check** belongs to others: the leader rebuilds a plan
through `WritePlan` with its own limits, and `ingest` checks a slice.

**A new version** is needed for any change to these bytes once a release has
them. `wire.cpp` then decodes both, and a reply is written in the version of its
request.

# Sessions, the worker pool and the transport

Status: **built: slices 1, 2 and 3** (design approved by the owner,
2026-10-25; tracked in #642). The second of the post-MVP designs (#487,
*Next*). Slice 1 replaced *Threading*, *I/O* and *Shutdown* in
`server_design.md`. The protocol the server speaks, and everything a client
sees, stays as `server_design.md` describes it.

## Why

Today's server couples three things: a connection has a thread, and the
thread holds the session's state on its stack and in its locals
(`server_design.md`, *Threading*). That is the usual design, and it is
there because most servers wait: on locks, on other transactions, on the
network. The layer never waits for another transaction
(`transaction_design.md`), so nothing forces the coupling, and it costs
something:
- a thread per connection, idle or not, so 1,000 mostly idle clients are
  1,000 threads;
- a thread blocked on its own socket for as long as a slow client takes;
- session state that exists only as the thread's control flow, so it
  can't outlive the connection or move between threads.

## The model

Three things, each with one owner:

| | What it is | Owned by |
|---|---|---|
| **Connection** | A socket, its input and output buffers, and message framing (`pg_wire`). | The I/O loop. |
| **Session** | A plain data structure holding the protocol's and SQL's state: the startup parameters, the block status (`I`, `T`, `E`), the open `Transaction` handle, the prepared statements and portals, and the pending implicit block. It has no thread and no lock. | Whoever is running it, one at a time. |
| **Worker** | A thread in a fixed pool. It runs one session's queued messages, then takes the next session. | The pool. |

The transport stays PostgreSQL's wire protocol (owner, 2026-10-24). While
it does, a connection maps to one session: the server keeps a
*connection-to-session map*. It is not a connection pool: clients still
open one cheap connection each, and nothing is pooled on their side. A
transport that names the session in each request, later, removes the
mapping (*Later: a session-aware transport*).

## The I/O loop

Sockets are non-blocking and owned by one event loop on libuv (owner,
2026-10-24). libuv is MIT-licensed C, compiled once, and uses epoll on
Linux and kqueue on macOS. Asio was the alternative; it is larger, and
being header-only it would cost every translation unit that includes it.

The loop's work, in plain callbacks:
1. **Readable.** Append the bytes to the connection's input buffer and cut
   out complete messages, with today's framing and the 64 MiB message
   bound. Append them to the session's queue, and schedule the session if
   it is idle.
2. **Woken by a worker** (`uv_async_send`). Write what the connection's
   output buffer holds. Write the rest when the write completes.
3. **Closed.** Free the connection in libuv's close callback, its only
   owner, once no worker holds its session.

Callbacks, not coroutines. The protocol logic never runs in the loop: it
runs on a worker, on complete messages, with no I/O wait in the middle, so
there's no long sequential logic for a coroutine to hold. A coroutine
frame destroyed while a libuv request is pending would be a use-after-free;
a connection that frees itself in its close callback has one rule in one
place. The connection is an explicit state machine (startup, ready,
closing), as `pg_session` is today.

One loop thread to start. Moving to one loop per core is mechanical, since
nothing is shared between connections but the `Database` and the session
map.

## Running a session

**One session runs on one worker at a time, in message order.** The
protocol is sequential per connection, and a client may pipeline
`Parse`, `Bind`, `Execute` and `Sync` before reading anything. So a session
is *idle*, *queued* or *running*:
- the loop hands the bytes it reads to the session and makes an idle
  session queued;
- a worker takes a queued session, makes it running, cuts its bytes into
  messages, and runs them through today's `pg_session` logic, synchronously
  and to completion;
- when its queue is empty, the session goes back to idle. Otherwise it
  goes back to queued, behind the others.

**Lookahead at `Execute`.** Outside `BEGIN` and an open implicit block, an
`Execute` looks at the queued messages after it (`CONTRACT.md`,
*PostgreSQL wire-protocol server*):
- if the next message (past any `Flush` that already has another message
  queued behind it) is `Sync`, the statement runs with `Database::execute`
  (autocommit, with conflict retry);
- if the next message is `Flush` with nothing queued behind it yet, it
  opens the implicit transaction, runs there, and flushes its reply at
  once;
- if no message is queued after `Execute` yet, `Execute` stays at the head
  of the session's queue and the session returns to idle until the next
  message (or end of stream) arrives. A worker never blocks on the socket.

Each session has a small lock that guards only its handoff with the loop:
the bytes read for it, its unsent output and its state. Each worker has its
own queue with its own lock, and an idle worker takes sessions from the
others' queues. Taking a session gives the worker exclusive access to the
session's protocol and SQL state, and makes the previous worker's writes
to it visible; nothing inside that state is locked. The embedded API
already allows this: every `Database` call may come from any thread, and a
`Transaction` handle may move between threads as long as one thread uses
it at a time (`transaction_design.md`, *Shape*).

**Fairness.** A worker runs a session's messages up to the next point the
protocol replies at: `ReadyForQuery`, after a `Sync` or a `Query`. Then
the session goes behind the others, so one client's pipeline can't hold a
worker indefinitely. A single statement's memory is bounded by its budget
(`plan_api_design.md`, *The guarantee*), and its run time is bounded when
the statement timeout is set.

**An active session stays on its worker.** A client in a transaction sends
its next statement microseconds after reading the last reply. Handing the
session back to the loop between them costs an `epoll` wakeup and two
thread switches per statement. So while no other session is queued, the
worker that ran it waits up to 10 ms on the session's socket and runs the
next statement itself; the loop isn't reading that socket meanwhile. The
wait also watches the worker's `eventfd`, which a session queued on that
worker, a stop, a drop, a closed connection or shutdown writes, so the
session yields as soon as another needs the worker. A session goes to an
idle worker if there is one, else to a parked one, rather than behind a
worker that may be in a commit. An idle worker looks at another worker's
queue only when its length counter says it isn't empty.

**Replies.** A worker writes reply bytes at the points today's server writes
(`ReadyForQuery`, `Flush`, or past 64 KiB): straight to the socket with a
non-blocking `send` while the connection has no unsent output, or else to
the connection's output buffer, and it wakes the loop. A slow reader never
holds a worker. While a
connection's unsent output is past its bound (*Bounds*), the session isn't
scheduled for its next turn: its messages wait in its queue, and the loop
stops reading its socket, so TCP pushes back on the client.

## Commits and durability

A commit runs on the worker, as today (owner, 2026-10-24). The sync mode
decides whether it waits for the disk (`server_design.md`, *Durability*):
- `AT_EVERY_COMMIT`: the worker waits for its commit's `fdatasync`, which
  the engine's group commit shares with every commit in flight.
- `AT_INTERVAL` and `AT_FILE_ROTATION`: it doesn't. The commit is visible
  and acknowledged before it is durable, which is the trade-off those modes
  name.

Durability advances in sequence order. A session that reads a commit not
yet durable, and commits something based on it, gets a later sequence:
whenever its own commit is durable, so is what it read.

**This reverses one of `server_design.md`'s decisions.** It rejected a
worker pool because, under `AT_EVERY_COMMIT`, a connection would wait for a
worker that another connection's `fdatasync` holds. That is still true. The
wait is bounded by one `fdatasync` and is never on another transaction, so
"never wait" holds. The pool's size decides how many commits can be in
flight at once (*Decisions*, 6). If profiles show workers parked on the
disk, the engine could complete a commit asynchronously, but that is a new
engine primitive, and not part of this design.

## Lifetime, cancellation and shutdown

**Lifetime.** While a connection maps to one session, the session lives as
long as its connection. A connection that closes, or ends with `Terminate`
or a `FATAL`, ends its session: an open transaction is rolled back, its
prepared statements and portals are dropped, and the session is freed once
no worker holds it.

**Cancellation.** Today a `CancelRequest` closes its connection and
cancels nothing, and no `BackendKeyData` is sent. With sessions:
- startup sends `BackendKeyData`, a session id and a random secret;
- a `CancelRequest` naming both, on a new connection as the protocol sends
  it, marks the session's running statement cancelled;
- a running statement sees the mark where the runtime already checks its
  budget's deadline (`bc_budget::cancel` beside `deadline_ns`), as it reads
  and before it is run again after a conflict, and fails
  with SQLSTATE 57014 (`query_canceled`), as in PostgreSQL;
- a `CancelRequest` for a session that is not running a statement does
  nothing, as in PostgreSQL. The session is idle from `ReadyForQuery` until
  it takes the next message: taking it clears the mark, so a cancel from
  while it was idle is dropped. A cancel after that, even while `Parse` or
  a `Query` compiles, cancels the statement the command runs;
- a `CancelRequest` still gets through when the server is at
  `--max-connections` (*Bounds*).

**Timeouts**, with PostgreSQL's semantics and SQLSTATEs:

| Timeout | Ends | Error | Default |
|---|---|---|---|
| Idle in transaction | a session idle inside a transaction: it is rolled back and the connection closed | `FATAL 25P03` | 60 s (`--idle-in-transaction-timeout-ms 60000`, `0` = off) |
| Statement | a statement running past it | 57014, as a cancel | off (`--statement-timeout-ms 0`) |
| Transaction | a transaction open past it in total | `FATAL 25P04` | off (`--transaction-timeout-ms 0`) |
| Idle session | a session idle outside a transaction | `FATAL 57P05` | off (`--idle-session-timeout-ms 0`) |
| Startup | a connection that has not finished its startup, counted from its accept | closed, no reply (PostgreSQL's `authentication_timeout`) | 60 s (`--startup-timeout-ms 60000`, `0` = off) |

- **Idle in transaction is on by default.** An open transaction holds a
  snapshot (*Bounds*, *Snapshots*), and its share of the memory cap.
  PostgreSQL leaves it off by default; this difference is listed with the
  others.
- **The transaction timeout is off by default.** A long transaction that is
  busy, such as a report, is legitimate.
- **The statement timeout is the work budget's deadline,** which the runtime
  already checks. It fails as a cancel does.
- **The idle-session timeout** matters little while a session lives as long
  as its connection, since `--max-connections` bounds idle sessions. With a
  session-aware transport (*Later: a session-aware transport*) it becomes
  the session's lifetime.

Each session has one libuv timer, restarted when its state changes (idle,
idle in transaction, running). When it fires, the loop marks the session
and, if the session is idle, schedules it onto a worker so its transaction
is rolled back, the `FATAL` is sent, and the connection closes. No lock
and no wait. The timer only proposes: `Pool::expire` ends the session only
if it is still idle on that timeout and its deadline has passed. A timer
armed for an earlier idle period, or fired early on the loop's cached
clock, is refused, and the loop re-arms from the session's current
deadline.

**Shutdown.** The loop stops accepting. Running messages finish, and their
replies go out. Queued messages are answered with `FATAL 57P01`
(`admin_shutdown`), and open transactions are rolled back. Output keeps
draining under today's rule: a client still reading gets every byte, and
one that takes no bytes for ten seconds is dropped. Then the server calls
`Database::close()`.

## Bounds

None of them waits. A bound past its limit refuses, with the SQLSTATE
PostgreSQL uses.
- **Sessions.** `--max-connections`, as today: `FATAL 53300` past it. The
  next 16 connections past it are still taken in, each only for a
  `CancelRequest`, as PostgreSQL reads a startup packet before counting
  the connection: a full server is when a cancel matters most. Their
  startup packet is read; a cancel is acted on, an `SSLRequest` answered
  `N`, and a startup refused with `FATAL 53300`. Past those too, a
  connection gets `FATAL 53300` at once. The startup timeout (*Timeouts*)
  frees a place held by a connection that never sends its startup.
- **File descriptors.** When `accept4` fails with `EMFILE` or `ENFILE`, the
  listener stops accepting for 100 ms: the connection stays in the backlog,
  and is taken once a descriptor is free.
- **Workers.** A fixed pool (`--workers`, by default four times the cores,
  minimum 4; *Decisions*, 6).
- **A session's input.** At most 64 MiB of unrun messages. Past it, the loop
  stops reading the socket until the session catches up. This is TCP
  backpressure, not an error. Built, it holds by construction: the loop
  reads only while the session is idle, and a session is idle only once it
  has run every complete message it holds, so unrun input is at most one
  read (64 KiB) and one partial message, which the framer caps at 64 MiB.
- **A connection's output.** At most 64 MiB unsent. Past it, the session is
  not scheduled for its next turn until the client reads. Built as
  `SessionConfig::max_unsent_bytes`: unsent is the session's output buffer
  and the loop's queued and in-flight bytes, which `Pool::drain` records. A
  runnable session past it ends its turn held back, not idle, so the loop
  reads nothing more from it either; the drain that brings unsent under the
  bound queues it again. The check is between statements: one statement's
  reply can pass it, bounded itself by its rows counting against the
  statement budget. The bound is per connection and outside the memory cap.
- **Memory across sessions.** Each session can hold a transaction buffer
  (64 MiB, `TransactionOptions::max_bytes`) and run a statement with its
  memory budget (64 MiB, `planner_design.md`). With many sessions that is
  more than the machine has, so a global cap (`--max-memory-bytes`, by
  default half the machine's RAM; *Decisions*, 7) bounds the sum across
  sessions and fails with `53200` (`out_of_memory`). The planner design
  left this cap to this one. Built as one atomic counter per database
  (`DatabaseOptions::max_memory_bytes`): a statement reserves from it in
  steps of 1 MiB as its budget's count grows, never less than that count,
  and returns its reservation when it ends; taking a statement into its
  transaction moves the reservation for its writes to the transaction,
  which returns it when it ends. Taking a statement in never fails on the
  cap: the statement that would pass it does.
- **Snapshots.** A transaction holds its snapshot from its first statement
  to its commit or rollback; an autocommit statement holds one while it
  runs, and a prepared statement none. Taking one is O(1), but holding one
  is not:
  - it pins the key directory's version, so every node later writes replace
    stays alive until it is released. The cost grows with what the rest of
    the database writes meanwhile, up to a whole copy of the key directory
    (`docs/bytecask_design.md`, *Read path*: about 1.1 GB at 20 M
    keys, measured on the MariaDB plugin);
  - it keeps the disk blocks of the data files it references. Vacuum does
    not wait for it: it compacts and unlinks them anyway, and the snapshot
    reads on through its open descriptors (*Background vacuum*).

  The global cap can't count this. The pinned nodes are the engine's,
  shared by every snapshot of the same age, and not any one session's. The
  idle-in-transaction timeout bounds the case where a snapshot is pinned
  for nothing. `pg_stat_bytecask` (`server_design.md`, *Reading the counters*)
  gives `bytecask.keydir_nodes_parked` and `bytecask.keydir_versions_live`; the
  oldest open snapshot's age is tracked with the server's operational counters
  (#496).

## Background vacuum

The engine and `Database` reclaim disk only when called, so without a caller
an update workload grows the data directory without bound. The server calls:
`VacuumThread` (`server/vacuum_thread.cppm`), the MariaDB plugin's
`vacuum_loop` without its backup pause. Approved on #769.

| Flag | Default | Takes |
|---|---|---|
| `--vacuum` | `on` | `on` or `off`; `off` starts no thread |
| `--vacuum-fragmentation-threshold` | `0.7` | 0.0 to 1.0; a file qualifies above it, so 1.0 reclaims nothing, with the thread still running |
| `--vacuum-busy-interval-ms` | `500` | 10 to 3,600,000 |
| `--vacuum-idle-interval-ms` | `30000` | 100 to 86,400,000 |

Names, ranges and the pauses' defaults are the plugin's, fixed at startup. The
threshold's default is 0.7, not the plugin's 0.5: each vacuum commit stalls
writers (below), and on the plugin at 0.5 that cost 8 to 16% NOPM, more with
bigger files (#337). On this server with 64 MiB files (TPROC-C, 48 warehouses,
16 users, 8 GiB pool, `AT_INTERVAL`), 0.7 measured level with 0.5: NOPM within
1%, µs per commit within 0.4%, about 10% fewer files compacted, and 4 to 6%
more data on disk (16.6 to 16.9 GiB against 15.9 to 16.0). At 0.5, sealed
files hold about twice their live bytes at most, as long as vacuum keeps up;
at 0.7, about 3.3 times; at 0.9, about ten times.

**The loop.** A pass is one `Database::vacuum`, which reclaims at most one
file. It runs at once on start, then waits the busy pause after a pass that
reclaimed a file and the idle pause otherwise.

**Who owns it.** The server, not `Database`. `AtInterval`'s flusher is in
`Database` because a sync mode is a durability promise `Database` makes;
vacuum promises nothing, and when to run it is the host's policy, as in the
plugin. An embedded host calls `Database::vacuum` itself, and one that never
does never gets its disk back. `Database::close()` cancels a call in flight.

**Start and stop.** It starts before the loop threads, so a failed start exits
1, and before `main` pins itself to a CPU and unblocks the stop signals, so it
inherits neither. At a stop, `Database::close()` comes first: it cancels a pass
in flight and waits at most for its hint write and commit, and a later pass finds
the database closed and ends the thread.

**Failures.** A failed pass changes nothing readable. It is logged, and retried
after the idle pause: ENOSPC, EMFILE, or no file id left (#774). A lasting
failure is logged again every ten passes, five minutes at the default pause. A
failed unlink of the old file comes after the file was reclaimed, so it leaves
the old file for the next open to resolve.

A failure that left the engine degraded, or `DbDegraded`, logs and ends the
thread, as the flusher does, since no later pass can succeed. A failed `fdatasync`
in a pass degrades the engine and throws the I/O error, so after any failure the
thread asks `Database::is_degraded`, which makes the log name the failure at once
rather than after the idle pause. The server stays up and refuses writes, where
the plugin aborts.

**Snapshots.** Vacuum never consults them, and never waits for one. A
compacted file's source is unlinked at once, and a snapshot that reaches it
reads on through its open descriptor. What holding one costs:
- **Disk.** Until it is released, the source's blocks and the copy's both
  count: at most the bytes of the files that existed when the snapshot was
  taken, on top of what the database needs. They belong to unlinked files, so
  `df` counts them and `du` does not. A compacted file leaves `file_stats`, so
  vacuum doesn't pick it again.
- **Memory.** A remap replaces key directory nodes as a write does, so it adds
  to `keydir_nodes_parked`, under the bound *Bounds* gives.

No limit is added for this. An idle transaction is bounded by its timeout; a
busy one and a `WITH HOLD` cursor are not, which is the policy of *Bounds* and
`cursor_design.md`. Exposing the oldest snapshot's age is #496.

A moved key keeps its sequence, so the engine's conflict check doesn't see it
as a change: a transaction open across a vacuum reads its snapshot and commits.

**Writers stall during a vacuum's commit (#337).** This breaks the design
philosophy's predictable write latency until #337 is fixed, and is shipped
knowingly, since the alternative is a server that fills its disk. The commit
remaps each live key of the compacted file with writers held out. On the
plugin at 32 warehouses that was 0.23 to 1.39 s per commit with 512 MiB files
at 0.5; this server's files are 64 MiB, and a file at the threshold is at most
`1 - threshold` live, so a higher threshold shortens each stall. Under
`AT_INTERVAL` and `AT_FILE_ROTATION` a commit usually adds one `fdatasync` of
the active file too, since what it drops must be superseded durably.

**File ids (#774).** A compaction takes a file id, as a rotation does. With
disk use bounded, a server that never restarts can reach the 2^20 per process
before it fills its disk, and past that a write needing a new file is refused
until a restart.

`retain_after` stays at `kNoRetention` while the layer has no followers, and
the layer has no `create_manifest` for vacuum to pause for. Both are #496's.

## Prepared statements and portals

Named prepared statements and portals are part of the session, as the
protocol defines them, and portals still end with their transaction. A
named statement holds its text and its record (parameter types, result
columns, command, version), not a plan: each use resolves the text where it
runs, through the open block's transaction or in autocommit, where the
plan comes from `Database::prepare`'s cache, which is shared by every
session and keyed by statement text (server_design.md, *Extended query*).
#549 bounds that cache; holding no plan, a named statement keeps nothing
the cache may evict. A SELECT portal bound in a block holds what its plan reads
(`PortalReads`), so that a DDL of the block on it is 55006; a `ROLLBACK TO`
drops the portals bound since its savepoint, and a simple `Query` the
unnamed portal, as in PostgreSQL (server_design.md, *Extended query*).

## TLS and authentication

Neither is in the server (owner, 2026-10-24). A terminating proxy in front
of it owns both, and the server listens on loopback and trusts it. It
already warns when `--listen` names an address that isn't a loopback one.
- **TLS.** The server answers `SSLRequest` with `N`, as today. A client on
  libpq 17 or later can use direct TLS (`sslnegotiation=direct`, ALPN
  `postgresql`), which any TLS terminator handles. An older client needs a
  proxy that speaks PostgreSQL's in-band negotiation, such as Envoy's
  PostgreSQL filter or pgbouncer.
- **Authentication.** Behind a proxy every connection comes from the
  proxy, so the server can't tell clients apart, and trusting the proxy is
  the model. Client certificates checked by the proxy fit it. Password or
  SCRAM authentication in the server would also need the client's identity
  passed through (the PROXY protocol header), and is not planned.

## Later: a session-aware transport

A request names its session, and a session outlives any one connection: a
client can reconnect and continue. That needs a session id and secret (the
cancellation key above), an owner, and an idle timeout, because an idle
open transaction holds a snapshot, and a snapshot keeps the disk blocks of the
files vacuum reclaims (*Background vacuum*). The connection-to-session map
then goes.

## Tests

- **Nothing a client sees changes.** `tests/server/test_wire.py` and the
  proof machine's wire target pass unchanged. That is the main proof that
  the rewrite keeps the protocol.
- **Sessions move between threads.** With two workers and many sessions,
  each session's replies stay in its message order, and a session's
  messages run on more than one worker over a run. Under ThreadSanitizer.
- **Nobody holds a worker.**
  - A client that stops reading a large result holds no worker: with one
    worker, another session's statement still runs.
  - A long pipeline from one session doesn't starve another.
- **Cancellation.** A `CancelRequest` with the right key fails a long
  statement with 57014, and one with a wrong key or on an idle session does
  nothing.
- **Timeouts.** Each one ends what it names with its SQLSTATE, an
  idle-in-transaction timeout rolls back, and a session that stays busy is
  never timed out as idle.
- **Shutdown.** Today's shutdown tests carry over: the slow reader gets
  every row and then 57P01, and the stalled one is dropped after ten
  seconds.
- **The HammerDB gate and the in-process harness**, before and after, at 1,
  16 and 48 users, with the numbers in the PR that switches the server.

## Slices

1. **The model at parity (built).** The libuv loop, the session structure, the
   per-session queue and the worker pool. The protocol and everything
   observable are unchanged, and `test_wire.py` passes as it is. The thread
   per connection is removed in the same PR.
2. **Cancellation and timeouts (built).** `BackendKeyData`, `CancelRequest`,
   57014, and the four timeouts. A statement runs with `ExecutionOptions`
   (`Database::execute`, `Transaction::execute`): its session's
   `CancelFlag` and the earlier of its statement and transaction deadlines,
   both read where the runtime charges its reads
   and between the attempts of an autocommit statement. Each connection has one
   libuv timer, armed while its session is idle; it schedules the session to
   end with the `FATAL`.
3. **Bounds (built).** The input and output bounds, and the global memory
   cap. The input bound needed no code: slice 1's loop already reads only
   an idle session.

## Proposed `CONTRACT.md` changes

- **Added (slice 2):** a `CancelRequest` with the session's key fails its
  running statement with 57014, and cancels nothing else.
- **Added (slice 2):** each timeout ends what it names with PostgreSQL's
  SQLSTATE; a transaction a timeout ends rolls back.
- **Added (slice 3):** a statement or transaction that would pass the
  server's memory cap fails with 53200 (`out_of_memory`).
- **Narrowed (slice 2):** "A `CancelRequest` closes the connection with
  nothing done" goes.
- **Added (#769):** `Database::vacuum`, and the server's background vacuum and
  its flags.
- **Unchanged:** startup, the block status, transaction control, the text
  forms and shutdown, as `server_design.md` states them.

## Decisions

The owner's, in the discussions of 2026-10-24 and 2026-10-25:
1. A session is a mutable data structure, decoupled from the connection and
   from the thread that runs it: since nothing waits, nothing requires
   coupling them.
2. The transport stays PostgreSQL's wire protocol. The server maps
   connections to sessions and runs their requests as tasks on a worker
   pool. A session-aware transport may remove the mapping later.
3. Commits run on the worker. The sync modes are the durability trade-off:
   no reads are held back, and there are no separate commit threads.
4. Non-blocking I/O through a framework: libuv, not Asio, with plain
   callbacks rather than coroutines.
5. No TLS and no authentication in the server: a terminating proxy in front
   owns both, and the server listens on loopback and trusts it.
6. The worker pool's size is four times the cores by default (minimum 4) and
   configurable (`--workers`): a worker waits on `fdatasync` under
   `AT_EVERY_COMMIT`, and waits for the client's next statement between the
   statements of an active burst, so the pool is larger than the cores.
   Measured on the 48-user gate (48 warehouses, 2 + 5 min): `AT_EVERY_COMMIT`
   57,109 NOPM against 39,530 with 48 workers, and `AT_INTERVAL` (1,000 ms)
   150,208 NOPM at 48 users and 146,169 at 16.
7. A global memory cap (`--max-memory-bytes`, by default half the machine's
   RAM) bounds the bytes every session's transaction buffers and statement
   budgets hold; passing it fails with `53200` (`out_of_memory`) and never
   waits.
8. Cancellation and timeouts come in slice 2, after slice 1 proves parity.
9. libuv comes from xmake's `libuv` package on `sql_layer_server`.
10. The idle-in-transaction timeout is 60 seconds by default
    (`--idle-in-transaction-timeout-ms 60000`), and `0` turns it off.
    `pg_stat_bytecask` reports the engine's parked key-directory counters.

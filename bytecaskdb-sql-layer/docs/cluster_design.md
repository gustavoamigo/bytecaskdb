# The SQL Layer on a Cluster

Status: **design, approved by the owner on 2026-12-30** (#981). No code yet.

A server opened on a `Node` of `bytecaskdb-cluster`
(`bytecaskdb-cluster/docs/cluster_design.md`) runs SQL on its own copy of the
database and commits through the leader. A client connects to any node, runs
DML and DDL there, and does not need to know which node leads. The leader may
be a process with no SQL in it.

The layer is close to this already:

- **A commit is a plan, not a statement.** What crosses to the leader is the
  rows and index entries a transaction computed, with guards on what it relied
  on. The leader needs no catalog.
- **Every commit goes through one function**, `apply_batch_or_unknown`: DML,
  DDL and transactions.
- **The catalog is in the engine**, so another node's schema change arrives
  with the data.
- **Every plan guards the definition of the tables it writes**, and every DDL
  guards the catalog's version. A plan made on an old definition is a conflict
  at the leader.

## What a client sees that differs from one node

| On one node | On a cluster |
|---|---|
| SERIALIZABLE is available. | It is refused, 0A000. The level is snapshot isolation (*Isolation on a cluster*). |
| A conflict is a concurrent commit on the same key. | The same, more often: a node can be behind, and an insert may be refused because the leader no longer remembers old deletes (`TooOld`). Both are 40001. |
| 08007 needs a failing disk. | Also when the leader dies, or stays out of reach, with a commit in flight. |
| A commit can skip its `fdatasync` (`SyncMode`). | `bytecask.synchronous_commit` selects `'local'` (default: `Ack::Caller`, leader + calling node synced, immediate local-session consistency) or `'on'` (`Ack::Majority`, synced on a majority of voting members, survives every failover). `open` refuses `SyncMode::NoSync` / `AtInterval`. |
| A new snapshot sees every commit that returned. | Under `synchronous_commit = 'local'` (default), DML reads pin `node.db()->snapshot()` so a session immediately sees its own `Ack::Caller` writes (DDL always commits with `Ack::Majority` and reads/publishes `LiveCatalog` against `node.snapshot()`). Under `synchronous_commit = 'on'`, all reads pin `node.snapshot()` (majority-committed only, never rolls back). Another connection, on this node or another, may be behind; a `'local'` commit may not yet be visible to an `'on'` session on the same node until majority replication catches up or the `'on'` session calls `catch_up()`. A session that changes from `'local'` to `'on'`, or runs DDL outside a transaction, waits for its own. |
| A new connection reads at once. | Its first read waits only for **orphaned** commits on this node (statements whose client socket disconnected mid-commit or during an autocommit retry) and any unreached position they or a disconnected connection left behind, plus node-wide `Unknown` / startup `catch_up()`. Healthy in-flight statements (such as a retrying `CREATE INDEX` on another live session) do not stall new logins. |
| There is no leader to lose. | With no majority reachable, a commit that writes is refused with nothing written. Reads go on from committed snapshots, except on a node that has just started or has an unsettled `Unknown`, on a connection whose own last commit or refusal has not reached the node, for a committed snapshot on a connection whose own last `'local'` commit is not on a majority yet, or on a new connection waiting on an orphaned commit or, for a committed snapshot, on a `'local'` commit of a connection that has closed. |
| After 08007 and a reopen, a read shows whether the commit happened. | Once a healthy leader answers, a read on the same node shows it, on any connection, in a transaction begun after the error. On another node a missing row proves nothing: a driver that is given several hosts must not go to another one to find out. |

## Opening a database on a node

`Database::open` opens its own engine today. It gains a second form that takes
one that is already open, through an interface of the layer's own. The layer
then links nothing of the package, and an embedded user of one database sees no
change. The server connects the two. The interface has:

- **snapshot**, for majority-committed reads (`Node::snapshot()`): used by
  `synchronous_commit = 'on'` sessions, by DDL outside a transaction, and by
  `LiveCatalog` so schema state and `'on'` reads never observe uncommitted rows
  or roll back. It throws while a node that has just started has nothing to
  show; a first read waits for `catch_up()` there, so it comes after that. The
  catalog is loaded from that first committed snapshot, and opening the
  database reads none;
- **the `DB`**, as `const`, asked for at each use because a node that is
  rewound or copied replaces it. Used for counters, engine state, and
  `synchronous_commit = 'local'` DML reads (`db()->snapshot()`), also those of
  a transaction that then runs DDL, which expose locally synced `Ack::Caller`
  writes (rows read there before majority replication may be lost on failover);
- **commit**, a `WritePlan` with `Ack` (`Ack::Caller` for `'local'` DML,
  `Ack::Majority` for `'on'` and for all DDL) returning an outcome, a position,
  and whether this node holds it;
- **wait** (taking `Ack`) and **catch up**, as `Node` has them, with a way to
  end both early;
- **node number**, from `Node::node_number()` (allocated monotonically
  `1..32,767` in `TermRecord`), for hidden row ids;
- **can write**, for what is refused at the statement, such as DDL in a
  transaction;
- **the largest plan it takes**, which bounds what a DDL gathers;
- **vacuum**, since the node knows what other nodes need;
- **resume**, to trigger an immediate `DB::resume()` attempt.

The server offers its operator and controller `add_member`, `remove_member`,
what `status()` / `stats()` / `/health` shows, and commands that run
`Node::initialize` and `Node::make_record` while the server is stopped.

With that form, `Database` does not close the engine, and runs no `AtInterval`
flusher, since every commit is synced on the leader and calling node
(`Ack::Caller`, default) or on a majority (`Ack::Majority`).

**`bytecask.synchronous_commit` (session/database GUC, default `'local'`):**
- `'local'` (default): DML commits with `Ack::Caller` (leader synced + calling
  node synced; 0 follower RTTs on the leader, 1 RTT / 2 durable copies from a
  follower when `here = true`) and DML reads pin `node.db()->snapshot()` so the
  local session immediately reads its own writes (until a failover undoes an
  un-replicated write). On a 3-node cluster, a follower-originated commit with
  `here = true` is on 2 of 3 nodes and survives a single-node crash when the
  controller names the highest-ranked promising node, whereas a leader-originated
  commit (1 copy) can be lost if the leader crashes before any follower pulls it;
  on 5+ nodes, a follower-originated commit holds 2 durable copies and does not
  guarantee surviving a leader crash if a majority of the other nodes promises
  without the caller. **DDL always commits with `Ack::Majority`** regardless of this
  setting so `LiveCatalog` never publishes an uncommitted or rolled-back
  schema. Startup (first read after restart) and post-`08007` (`Unknown`)
  recovery still run `catch_up()` (which confirms a majority), so `'local'`
  removes majority waits on steady-state DML, not on crash/08007 recovery.
- `'on'` (or `'majority'`): commits with `Ack::Majority` and pins transaction
  snapshots from `node.snapshot()` (majority-committed writes only, never rolls
  back, zero data loss on any minority failure). Because `'on'` reads only
  majority-committed state, a `'local'` commit on the same node is not visible
  to another `'on'` session until majority replication catches up (or the
  `'on'` session calls `catch_up()`). A session that changes level does not
  miss its own writes: its next committed snapshot waits for them (*What a
  connection must see*).

How long a commit may wait is a `DatabaseOptions` value of its own, not the
statement's deadline: a statement timeout must not turn a commit into 08007.

The parts of the layer that only read take a `Snapshot` or a `const DB&`, so a
write that goes around the commit function does not compile.

## Commit outcomes as SQLSTATEs

`apply_batch_or_unknown` decides that an outcome is unknown when the local
engine has just degraded. A lost reply degrades nothing, so with a node the
outcome comes from the reply:

| Reply | The layer reports |
|---|---|
| `Committed` | success |
| `Conflict`, `TooOld` | a conflict: retried in autocommit, else 40001, or 23505 for a taken key |
| `NotApplied` | an error of its own that says nothing was written, class 57 |
| `Unknown` | `TransactionResolutionUnknown`, 08007 |

- **A refusal is classified from the local copy.** `conflict_or_duplicate`, and
  `head_version` for a transaction with DDL, read the local engine to tell
  23505 from 40001. The node waits until it shows the leader's position before
  reporting a refusal, so the local engine holds the commit that won. If the
  wait ran out, the answer is 40001.
- **A conflict of an autocommit DDL is 40001.** Today a DDL that conflicts on
  every attempt throws a `std::runtime_error`, XX000. On one node only a write
  that raced a backfill can cause it. On a cluster any other node's DDL can.

## What a connection must see

**After an `Unknown`, and after a start, the node catches up first.** No
transaction or statement takes a new snapshot on it, on any connection, before
a `catch_up()` begun since has succeeded. The first one that needs a snapshot
calls it, and the others wait for that call. If it ends early, by its time or
by a cancel request, after the leader has answered, the node keeps the
position, and the next one waits for that. It does not count for an `Unknown`
returned after that `catch_up()` began: then the node asks again. Asked again
every time, the leader would give a newer one each time, and a node that is
further behind than the limit would refuse every read. Without the catch-up, a
client could lose the reply to an `INSERT`, read that the row is not there, and
insert it again: the table would hold both.

- *On any connection*, because a pool that drops a connection on 08007 hands
  out another one, often one that was already open.
- *After a start*, because the node may have been stopped with a commit in
  flight, and keeps no trace of it. The client saw its connection break, and
  reads on a new one to learn whether its row is there.
- *On the leader too*, after its own disk write failed: `resume()` may bring
  the write back.

A read on this node is then conclusive: the row is there, or it never will be.

**A position is kept per connection.** The server keeps it. An embedded caller
gets it with the result or the error, and gives it to its next call, also to a
database it has opened again. Each result and each error returns everything that
is still to be waited for, a read's too, so the caller keeps only the last one it
got. That can be two positions, a commit's and a refusal's.

- **A reply with `here = false`**, `Committed` or a refusal, leaves its
  position **tagged with its required `Ack` level** (`Ack::Majority` for DDL,
  `synchronous_commit = 'on'` commits, and all refusals; `Ack::Caller` for
  `synchronous_commit = 'local'` DML). The next new snapshot waits for it at
  that `Ack` level or a higher one — so a `'local'` session that just ran `CREATE TABLE`
  (`Ack::Majority`) with `here = false` always waits for `node.snapshot()`
  before `Parse` or DML rather than racing `LiveCatalog` and getting `42P01`.
  For a commit, the write is not visible on this node yet. For a refusal, a
  retry before that would lose to the same commit again.
- **A `'local'` commit leaves its position with `here = true` too.** The node
  holds the write then, but `node.snapshot()` does not show it before a majority
  holds it. The connection keeps the position until `node.snapshot()` shows it,
  and the snapshot it takes next decides the level of the wait:
  - one from `node.db()` waits at `Ack::Caller`, which returns at once while the
    node holds the write. So `'local'` DML does not wait for a majority because
    of a `'local'` commit;
  - one from `node.snapshot()` waits at `Ack::Majority`. That is the next
    transaction after `SET bytecask.synchronous_commit = 'on'`, and every DDL
    that takes its own snapshot, also in a `'local'` session. Without the wait,
    the transaction would miss the session's own `INSERT`, `CREATE TABLE AS`
    would copy the table without it, and a `CREATE INDEX` would conflict with
    it.
- **A snapshot from `node.db()` is checked again once it is pinned.** The node
  may rewind between the wait and the pin, and the snapshot then lacks a commit
  that the wait called `Reached`. So the layer checks that the pinned snapshot
  holds each position, by sequence and marker. If one is missing, it drops the
  snapshot and waits again, within the same limit. `node.snapshot()` never goes
  back, so it needs no second check.
- **DDL in a transaction uses the transaction's snapshot**, as on one node, and
  does not wait once the transaction has one. As the first statement it waits
  like any other for the snapshot of the session's level. That may be one from
  `node.db()`, which shows the session's own writes. The transaction then
  commits at `Ack::Majority` with all it holds. The leader refuses a plan whose
  base is on another history, so once the commit returns success, everything
  the transaction read is on a majority too.
- **The position of a refusal is kept beside that of a commit**, not in its
  place. After a failover that lost the commit, the next plan is refused because
  its base is on another history. With the commit's position gone, nothing would
  tell the client that its write is lost.
- **A commit that wrote nothing leaves nothing**, such as one after `SELECT …
  FOR UPDATE` alone. Its position is only where the leader was. Kept, it would
  refuse the connection's next read if the leader dies.
- **A new connection waits only on orphaned commits**, not on healthy running
  statements of other live connections. When a client socket disconnects while
  its statement has a commit in flight (or is retrying an autocommit statement
  whose commit was refused), the server marks that statement as **orphaned**
  and tracks it until its commit/retry finishes. Before taking its first
  snapshot, a new connection waits for:
  1. every currently orphaned statement to finish (statements orphaned *after*
     the new connection arrived do not hold it back); and
  2. the highest unreached `(Position, Ack)` watermarks left by any `Committed`
     write with `here = false` whose connection has since disconnected —
     including when an idle connection tears down while holding an unreached
     `Committed` position (`conn.must` for a write commit is flushed into the
     node-wide majority or caller watermark according to its tagged `Ack` on
     disconnect, never for a refusal or a write-nothing lock commit). The
     watermarks are kept by the node until reached, or until `wait()` answers
     `OtherHistory`, and end with the node's process, where startup
     `catch_up()` covers them.

     A `'local'` commit leaves its watermark with `here = true` too, until
     `node.snapshot()` shows it. The new connection takes over the watermarks
     once the orphaned statements it waits for have finished, since those leave
     some too. It keeps each until `node.snapshot()` shows it, not only for its
     first snapshot: that is often a `'local'` one, and a later one may
     not be. It waits for them as for a commit of its own: at `Ack::Caller`
     before a snapshot from `node.db()`, at `Ack::Majority` before one from
     `node.snapshot()` or for a commit at `Ack::Majority`. The node keeps the
     highest position of each marker and `Ack`, not one for all markers: a commit
     that a failover lost can have a higher sequence than one made after it.
  Because healthy live sessions are not waited for, a long-running or retrying
  `CREATE INDEX` on another session never stalls unrelated logins. Without
  tracking orphaned commits, a client whose socket broke during an `INSERT`
  could reconnect, read no row, and insert a duplicate.

  Three cases remain outside this guarantee: a statement on a broken connection
  that had not yet entered its commit phase when the socket closed (it is
  aborted before committing, or may race as on one database), a half-open TCP
  connection until the server detects socket close or keepalive timeout, and a
  connection that was already open before the disconnect.

These waits run before anything is bound outside an open transaction's
snapshot, and before a snapshot is pinned. So `Parse`, `Bind`, `Describe` and
`Database::prepare` wait too: a driver's `Parse` of an `INSERT` into the table
its connection has just created would otherwise be 42P01. `BEGIN` and `SET`
bind nothing and never wait. Once a transaction has its snapshot, its
statements and a `FETCH` do not wait. `Parse`, `Bind`, `Describe` and
`Database::prepare` outside a transaction pin no snapshot of the data: a
`'local'` commit holds them at `Ack::Caller` at most, at either level, since it
changes no catalog. Two waits come after a pin, both for a snapshot from
`node.db()`: the second check above, and the one for a newer catalog (*Seeing
another node's schema changes*). Each drops the snapshot and pins a new one.

How long these waits may take is a `DatabaseOptions` value too, on by default,
since a statement often has no deadline and DDL ignores it. An earlier deadline
ends them, and so do a cancel request, `close()`, and a stop of the server,
which calls `close()` only after its statements have returned. If a wait runs
out, the call is refused with an error of class 57: not 08, on which pools drop
the connection, and not 40001, on which drivers retry. `SELECT 1` is refused
too. Transactions that already have their snapshot go on. In the server such a
wait holds no worker: the session is queued again when the wait ends. Otherwise
as many waiting sessions as there are workers would stop all the others. A
commit does hold its worker, up to its own limit.

**If `wait()` answers `OtherHistory`:**
- For a committed position: cannot occur for an `Ack::Majority` commit during
  automatic failover, because it is durable on a majority and survives every
  failover (`wait(..., Ack::Majority)` compares strictly against committed
  snapshots and waits for any local rewind or copy to catch up). For an
  un-replicated `Ack::Caller` commit abandoned by failover (or after
  destructive operator disk-loss recovery), the node rewinds via
  `DB::truncate_after` (or copies), and the layer drops the connection's stale
  position and refuses that one call with a class 57 operational error so the
  client does not silently miss its own write and later calls are not wedged
  forever.
- For a refusal position: drop the position and continue.
- For a watermark of a connection that is gone: drop it and continue. The commit
  was not this client's, and a read shows that it is gone.
- For a kept `catch_up()` position: ask the leader again.

## Seeing another node's schema changes

`LiveCatalog` assumes that it makes every schema change of its database. Two
things follow, and both must change. They apply to a node that leads too, once
other nodes can run DDL.

- **A new table is not found.** A statement is bound against the last catalog
  this process published. Only `LiveCatalog::pin()` notices a newer one in the
  engine, and binding comes first. On an idle node, `SELECT * FROM t` right
  after another node created `t` fails with 42P01, and does so again on each
  attempt. *Change:* a statement is bound against a catalog at least as new as
  the committed snapshot holds when it starts.
- **A DDL can stall every statement of its node.** `commit_locked` marks a
  publication in progress for the whole commit, and `pin()` waits for it when
  the engine is ahead of the catalog. That is an instant today. On a cluster
  the node can ingest the DDL while its reply is lost, and every statement
  waits until the deadline. *Change:* `pin()` never waits. When the versions
  differ it loads the catalog from its own snapshot, as it does already for a
  change it did not make.

Two rules keep the published catalog right without the wait:

- **DDL always commits with `Ack::Majority`, and `LiveCatalog` is only ever
  loaded from and published against committed `node.snapshot()`.** It is only
  ever replaced by a newer version, by `pin()` and by a DDL commit, comparing
  and replacing in one atomic step. A DDL commit publishes its own only when
  `node.snapshot()` shows it (`here = true`). Otherwise the catalog could
  expose an uncommitted DDL that rolls back on failover, or move ahead of
  `node.snapshot()` for `synchronous_commit = 'on'` sessions.
- **Nothing at `synchronous_commit = 'local'` pairs an older catalog with a
  newer `db()->snapshot()`**, neither DML nor a transaction that runs DDL. If a
  `'local'` statement or transaction pins
  `db_snap = node.db()->snapshot()` during the brief commit window of an
  in-flight DDL (after `apply_batch` or `ingest()`, before majority ack
  advances `node.snapshot()`) and observes
  `catalog_version(db_snap) != catalog_version(node.snapshot())`, it **must
  not** load `LiveCatalog` from `db_snap` and **must not** execute against
  `db_snap` with the older catalog (which would allow
  `ensure_unchanged(table_record_key)` to pass against an uncommitted
  `CREATE INDEX` and corrupt the secondary index). Instead, it waits via
  `wait(pos_of(db_snap), timeout, Ack::Majority)` for `node.snapshot()` to
  catch up to `db_snap` (or refuses with class 57 on timeout; on `OtherHistory`,
  a failover dropped that DDL, and it goes on) and then re-pins
  from the committed catalog, and checks the new snapshot for the connection's
  positions again. In steady state without concurrent DDL,
  `catalog_version(db_snap) == catalog_version(node.snapshot())` and no wait
  occurs.
- **Catalogs are compared by version, not by address.** `commit_locked` refuses
  a DDL whose base is not the published object. Two statements that both load a
  version another node made hold two objects of it, and one would get 40001 with
  no other DDL. The plan's guard on the version already decides.

This removes the generation counter, and with it the one wait of a statement
for another's work that `Database` still documents.

## DDL from any node

A DDL's plan is as safe to send as any other. It guards the catalog's version,
so of two on any nodes one conflicts, and object ids cannot be given out twice.
A backfill guards the table's rows, so a write that races it is a conflict.

The limit is size. `CREATE INDEX` on a large table carries every index entry to
the leader and back to every node, and the leader reads every row key of the
table to check its guard. The limit on what a backfill gathers becomes the
smaller of today's 1 GiB and the largest plan the node takes, less room for the
plan's guards and encoding, so it is refused while it is gathered, not at the
commit. The error is 54000 for every statement; today an autocommit `CREATE
INDEX` or `ADD COLUMN` past the limit is XX000.

Two releases of the layer can share a cluster only while neither writes a
catalog record the other cannot read. A node that meets a newer format refuses
every statement, so nodes are upgraded before a new kind of object is created.

## Hidden row ids that nodes cannot share

A table with no primary key takes its row ids from a counter in memory, seeded
once from the greatest id in the table. Two nodes would draw the same ids. No
row would be lost: the insert checks its key locally, and the leader checks it
again. But inserts would fail with 23505 on a table that has no key, or
conflict with each other, and `CONTRACT.md` promises neither happens.

Each node draws from a range of its own: a **row id node number**, `1..32,767`,
in the bits above the low 48, and the count below them. **The number is
allocated automatically inside `TermRecord`** when the cluster is created
(`make_record`) or when a member is added (`add_member`), via a monotonic
never-reused counter (`TermRecord::next_node_number`), and read through
`Node::node_number()`. Operators never manage row-id integers by hand.

- Rows that exist today, and those of `CREATE TABLE AS`, which numbers its rows
  from 1 within the plan that creates the table, are in range 0. A database
  opened without a cluster keeps using it.
- The seed is the same one-step reverse scan, over the node's own range. An
  insert whose snapshot is older than the seed scans that snapshot too, and
  moves the counter past what it finds. A row deleted between the two would
  otherwise give the insert an id its snapshot still holds, which is 23505. One
  database has this fault today, after a reopen
  ([#979](https://github.com/gustavoamigo/bytecaskdb/pull/979)).
- The seed must hold every row this node wrote before a restart, also the ones
  it had not received when it stopped. The `catch_up()` that comes before the
  node's first snapshot (*What a connection must see*) brings them and ensures
  `Node::node_number()` is non-zero. It comes before the snapshot of every
  transaction that can write, so none of those is older than it. An `INSERT`
  into a keyless table refuses with a class 57 error if `Node::node_number()`
  is `0` (never falling back to reserved range `0`).
- The count stops at the end of the range, not at the largest 64-bit integer:
  past it is the next node's range. An insert there is refused.
- **A number belongs to one node id for good.** Because `TermRecord` allocates
  from a monotonic `next_node_number` and permanently retains retired ids'
  entries in `node_numbers` (never reusing numbers of removed nodes), a commit
  of a stopped or removed node can never collide with a newly added node, and a
  re-added node id reuses its original slot.

A stored counter in the database was rejected again, for the reasons in
`catalog_design.md` (*Tables without a primary key*), and one more: reserving
ids would be a commit to the leader in the middle of a statement.

## Isolation on a cluster

**A cluster supports snapshot isolation**, the layer's default level, on every
node. A transaction reads one snapshot of its node, a committed one at
`synchronous_commit = 'on'`. Its commit is
refused with 40001 if another transaction, on any node, changed a row it writes
since that snapshot. The snapshot may be older than the latest commit on
another node. As on one database, write skew is possible, and `SELECT … FOR
UPDATE` prevents it for the rows it reads.

**SERIALIZABLE is not supported.** It is refused on every node, the leader
included, so that a client gets the same answer wherever it connects: 0A000,
with the hint to use REPEATABLE READ. It needs a design of its own. That design
must at least cover a transaction that only reads: its node can be behind, so
it can miss a commit that has already returned, which SERIALIZABLE forbids and
no check at the leader catches.

A database opened without a cluster keeps SERIALIZABLE as it is today.

## Contract rows this changes

Each is named in the pull request that builds it:

- **DDL on a follower is 25006.** Narrowed to a follower that cannot commit.
- **08007.** Widened to a leader that cannot be asked or steps down mid-commit.
- **A key taken by a concurrent commit is 23505.** Narrowed: 40001 when this
  node has not yet received the commit that took it.
- **FOR UPDATE on a follower fails at commit.** Narrowed to a follower that
  cannot commit.
- **SERIALIZABLE is 0A000 on a follower.** Widened to every node of a cluster.
- **`SyncMode`.** On a node, only `AtEveryCommit`.
- **The 1 GiB batch limit** of a statement's writes, a backfill and
  `CREATE TABLE AS`. Narrowed on a node to the largest plan it takes. An
  autocommit backfill past the limit is 54000 instead of XX000.
- **Added:** 40001 for an insert whose snapshot is older than the deletes the
  leader remembers, the refusal when no leader can be reached, the refusal of a
  read on a node that has not reached a leader since it started or since an
  08007, on a connection that waits for its own last commit or for what refused
  it, or on a new one that waits for an orphaned commit or for a `'local'`
  commit of a closed connection, and what a read on another connection or node
  may miss.
- **Durability on failover.** Unchanged under `bytecask.synchronous_commit = 'on'`
  (`Ack::Majority`, and all DDL): a commit that returned survives every
  minority failover and never rolls back. Narrowed under the default
  `bytecask.synchronous_commit = 'local'` (`Ack::Caller`): DML is synced on the
  leader and calling node for immediate local visibility, and an un-replicated
  leader-originated write — or a follower-originated write on 5+ nodes if a
  majority of the other nodes promises without the caller — can be lost on
  failover.
- **Unchanged:** a table without a primary key keeps every row and its inserts
  never conflict with each other.

## How it is tested

The rules for what a connection must see, the catalog and the row ids were
checked as models before any code: *How the design was checked* in
`bytecaskdb-cluster/docs/cluster_design.md`.

Two and three databases in one process, over the package's in-process transport:

- a statement by text on an idle node, after another created its table;
- a `Parse` on the connection that has just created the table, before the node
  has received it;
- statements on a node whose own DDL has arrived and whose reply is withheld;
- inserts into one table without a primary key from three nodes at once, with
  restarts and member additions (`TermRecord`-allocated node numbers);
- a duplicate key taken on another node is 23505, not 40001;
- an `INSERT` at `'local'` while no other node pulls, then a read at `'on'`, a
  `CREATE TABLE AS` and a `CREATE INDEX` in the same session, and a read at
  `'on'` on a new connection after the first has closed: each waits, and sees
  the row once a majority holds it. A read at `'local'` does not wait;
- the same on a new connection that reads at `'local'` first, and by an embedded
  caller with a read at `'local'` between the `INSERT` and the read at `'on'`;
- a node that rewinds between the wait and the snapshot of a `'local'` read: the
  session is told that its `INSERT` is lost;
- a transaction at `'local'` that inserts and then runs `CREATE TABLE AS`: the new
  table has the row, and a failover that lost what the transaction read refuses
  its commit;
- the same `INSERT` lost in a failover: the session's next call is refused once,
  also after a refused commit, and a new connection is not refused;
- a lost reply to an `INSERT` into a table without a primary key, then a
  `SELECT`, then the `INSERT` again;
- the same with the `SELECT` and the `INSERT` on another connection that was
  already open, on a new one opened after the client's socket broke mid-commit
  (orphaned commit), on a new one opened after an orphaned commit returned with
  `here = false`, and on the node stopped with the commit in flight and started
  again;
- an `INSERT` whose socket breaks during the commit and whose commit is then
  refused as `TooOld`: the new connection waits for the orphaned retry;
- a healthy long-running or retrying `CREATE INDEX` on a live connection does
  **not** block a new connection's first read;
- an `INSERT` into a table without a primary key, in a transaction whose
  snapshot holds a row deleted since;
- an `UPDATE` refused with `here = false`, then retried;
- `SELECT … FOR UPDATE` and `COMMIT`, then a read after the leader died: not
  refused;
- two statements that load another node's catalog version at once, one of them
  in a transaction that then runs DDL;
- `close()` during a commit that is waiting;
- a node that is further behind than the limit on waits, under load, after a
  restart: it refuses, then serves a read once it has what the first catch-up
  asked for;
- more sessions waiting before a snapshot than the server has workers: a
  session that has its snapshot goes on, and a cancel request ends each wait;
- SERIALIZABLE is refused on every node, at each place that can ask for it;
- the SQL isolation check (`scripts/sql_isolation_check.py`) with clients on
  every node, for snapshot isolation.

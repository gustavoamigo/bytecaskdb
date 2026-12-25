# The SQL Layer on a Cluster

Status: **proposed**. No code yet.

A server opened on a `Node` of `bytecaskdb-cluster`
(`bytecaskdb-cluster/docs/cluster_design.md`) runs SQL on its own copy of the
database and commits through the leader. A client connects to any node, runs
DML and DDL there, and does not need to know which node leads. The leader may be
a process with no SQL in it.

The layer is close to this already:

- **A commit is a plan, not a statement.** What crosses to the leader is the
  rows and index entries a transaction computed, with guards on what it relied
  on. The leader needs no catalog.
- **Every commit goes through one function**, `apply_batch_or_unknown`: DML,
  DDL and transactions.
- **The catalog is in the engine**, so another node's schema change arrives with
  the data.
- **Every plan guards the definition of the tables it writes**, and every DDL
  guards the catalog's version. A plan made on an old definition is a conflict
  at the leader.

## What a client sees that differs from one node

| On one node | On a cluster |
|---|---|
| A conflict is a concurrent commit on the same key. | The same, more often: a node can be behind, and an insert may be refused because the leader no longer remembers old deletes (`TooOld`). Both are 40001. |
| 08007 needs a failing disk. | Also when the leader dies, or stays out of reach, with a commit in flight. |
| A commit can skip its `fdatasync` (`SyncMode`). | Every commit is synced on the leader and on its own node. `open` refuses the other modes. |
| A new snapshot sees every commit that returned. | It sees every commit of its own connection. Another connection, on this node or another, may be behind. |
| There is no leader to lose. | With none to reach, reads go on. A commit that writes is refused, with nothing written. |
| After 08007 and a reopen, a read shows whether the commit happened. | A read on the same connection shows it, with no reopen. On another connection it may not yet. |

## Opening a database on a node

`Database::open` opens its own engine today. It gains a second form that takes
one that is already open: a `const DB&`, and an interface of the layer's own for
everything else. The layer then links nothing of the package, and an embedded
user of one database sees no change. The server connects the two. The interface
has:

- **commit**, a `WritePlan` for an outcome, a position, and whether this node has
  reached it;
- **wait** and **catch up**, as `Node` has them;
- **can write**, for what is refused at the statement, such as DDL in a
  transaction;
- **the largest plan it takes**, which bounds what a DDL gathers;
- **vacuum**, since the node knows what other nodes need.

With that form, `Database` does not close the engine, and runs no `AtInterval`
flusher, since every commit is synced.

How long a commit may wait is a `DatabaseOptions` value of its own, not the
statement's deadline: a statement timeout must not turn a commit into 08007.

The parts of the layer that only read take `const DB&`, so a write that goes
around the commit function does not compile.

## Commit outcomes as SQLSTATEs

`apply_batch_or_unknown` decides that an outcome is unknown when the local engine
has just degraded. A lost reply degrades nothing, so with a node the outcome
comes from the reply:

| Reply | The layer reports |
|---|---|
| `Committed` | success |
| `Conflict`, `TooOld` | a conflict: retried in autocommit, else 40001, or 23505 for a taken key |
| `NotApplied` | an error of its own that says nothing was written, class 57 |
| `Unknown` | `TransactionResolutionUnknown`, 08007 |

- **A refusal is classified from the local copy.** `conflict_or_duplicate`, and
  `head_version` for a transaction with DDL, read the local engine to tell 23505
  from 40001; `written_changed` reads it to choose SERIALIZABLE's message. The
  node waits for the leader's position before it reports a refusal, so the local
  engine holds the commit that won. If the wait ran out, the answer is 40001.
- **A conflict of an autocommit DDL is 40001.** Today a DDL that conflicts on
  every attempt throws a `std::runtime_error`, XX000. On one node only a write
  that raced a backfill can cause it. On a cluster any other node's DDL can.
- **`Committed` with `here = false`** means the write is not on this node yet. The
  connection's next new snapshot waits for its position.
- **After `Unknown`**, the connection's next new snapshot needs a `catch_up()`
  that succeeds. Without it, a client could lose the reply to an `INSERT`, read
  that the row is not there, and insert it again: the table would hold both.

**What a connection must see** is therefore kept per connection: a position, or
"catch up first". The server keeps it. An embedded caller gets it with the
result or the error, and gives it to its next call.

It is met before anything is bound outside an open transaction's snapshot, and
before a snapshot is pinned. So `Parse`, `Bind`, `Describe` and
`Database::prepare` wait too: a driver's `Parse` of an `INSERT` into the table its
connection has just created would otherwise be 42P01. Once a transaction has its
snapshot, its statements and a `FETCH` do not wait. If the wait fails, the call
is refused as one with no leader to reach. Other connections go on reading.

## Seeing another node's schema changes

`LiveCatalog` assumes that it makes every schema change of its database. Two
things follow, and both must change. They apply to a node that leads too, once
other nodes can run DDL.

- **A new table is not found.** A statement is bound against the last catalog
  this process published. Only `LiveCatalog::pin()` notices a newer one in the
  engine, and binding comes first. On an idle node, `SELECT * FROM t` right after
  another node created `t` fails with 42P01, and does so again on each attempt.
  *Change:* a statement is bound against a catalog at least as new as the engine
  holds when it starts.
- **A DDL can stall every statement of its node.** `commit_locked` marks a
  publication in progress for the whole commit, and `pin()` waits for it when the
  engine is ahead of the catalog. That is an instant today. On a cluster the
  node can ingest the DDL while its reply is lost, and every statement waits
  until the deadline. *Change:* `pin()` never waits. When the versions differ it
  loads the catalog from its own snapshot, as it does already for a change it
  did not make.

Two rules keep the published catalog right without the wait:

- **It is only ever replaced by a newer version**, by `pin()` and by a commit. A
  commit publishes its own only when the node has reached it. Otherwise the
  catalog would be ahead of the engine, and the next `pin()` would swap the older
  one back.
- **Catalogs are compared by version, not by address.** `commit_locked` refuses a
  DDL whose base is not the published object. Two statements that both load a
  version another node made hold two objects of it, and one would get 40001 with
  no other DDL. The plan's guard on the version already decides.

This removes the generation counter, and with it the one wait of a statement for
another's work that `Database` still documents.

## DDL from any node

A DDL's plan is as safe to send as any other. It guards the catalog's version,
so of two on any nodes one conflicts, and object ids cannot be given out twice. A
backfill guards the table's rows, so a write that races it is a conflict.

The limit is size. `CREATE INDEX` on a large table carries every index entry to
the leader and back to every node, and the leader reads every row key of the
table to check its guard. The limit on what a backfill gathers becomes the
smaller of today's 1 GiB and the largest plan the node takes, less room for the
plan's guards and encoding, so it is refused while it is gathered, not at the
commit. The error is 54000 for every statement; today an autocommit `CREATE
INDEX` or `ADD COLUMN` past the limit is XX000.

Two releases of the layer can share a cluster only while neither writes a catalog
record the other cannot read. A node that meets a newer format refuses every
statement, so nodes are upgraded before a new kind of object is created.

## Hidden row ids that nodes cannot share

A table with no primary key takes its row ids from a counter in memory, seeded
once from the greatest id in the table. Two nodes would draw the same ids. No row
would be lost: the insert checks its key locally, and the leader checks it again.
But inserts would fail with 23505 on a table that has no key, or conflict with
each other, and `CONTRACT.md` promises neither happens.

Each node draws from a range of its own: a **row id node number**, 1 to 32,767,
in the bits above the low 48, and the count below them. The number is part of
the server's configuration.

- Rows that exist today, and those of `CREATE TABLE AS`, which numbers its rows
  from 1 within the plan that creates the table, are in range 0. A database
  opened without a cluster keeps using it.
- The seed is the same one-step reverse scan, over the node's own range.
- No range is seeded until a `catch_up()` has succeeded since the database was
  opened. Before that the node could lack rows it wrote before a restart, and
  seed below their ids. Opening does not need the leader: the first `INSERT`
  that needs an id makes the call, before its snapshot, and is refused with
  nothing written if it fails.
- Two nodes given one number by mistake get conflicts and false duplicates, not
  lost rows.

A stored counter was rejected again, for the reasons in `catalog_design.md`
(*Tables without a primary key*), and one more: reserving ids would be a commit
to the leader in the middle of a statement.

## SERIALIZABLE on a node that does not lead

Not decided: see *Open questions*. This section describes how it would work.

It is this layer's level, not the engine's. The engine has no serializable mode,
and neither does the package. This layer records what a transaction read and puts
it in the plan as guards. The leader checks them as it checks any guard, without
knowing the level. So nothing is added to the engine or the package for it.

Today the layer refuses it on a follower with 0A000 (`transaction_design.md`,
*Followers*; owner's decision of 2026-11-20), because a follower's snapshot may
miss a commit that has already returned. A `Node` could remove the reason. Every
execution at that level would call `catch_up()` just before its snapshot is
pinned, and be refused as one with no leader to reach when the call fails. Then:

- a transaction that writes is checked at the leader on everything it read, as
  on one node;
- one that does not write holds a snapshot with every commit that returned before
  it began, which is what the strict promise needs. Readers still never fail for
  what they read.

An autocommit statement pins at its first attempt. A transaction pins at its first
statement, which over the wire can be a `Parse`: a call made at `Execute` would
come after the snapshot is fixed.

The cost is a round trip and an ingest at the start of each such transaction,
and none can run without a leader. A database opened on its own engine in
follower mode, with no `Node`, keeps the 0A000: it has nothing to catch up with.

## Contract rows this changes

Each is named in the pull request that builds it:

- **DDL on a follower is 25006.** Narrowed to a follower that cannot commit.
- **08007.** Widened to a leader that cannot be asked.
- **A key taken by a concurrent commit is 23505.** Narrowed: 40001 when this node
  has not yet received the commit that took it.
- **FOR UPDATE on a follower fails at commit.** Narrowed to a follower that cannot
  commit.
- **SERIALIZABLE on a follower is 0A000.** Unchanged, unless the open question is
  answered with yes. Then narrowed to a follower opened without a node.
- **`SyncMode`.** On a node, only `AtEveryCommit`.
- **The 1 GiB batch limit** of a statement's writes, a backfill and
  `CREATE TABLE AS`. Narrowed on a node to the largest plan it takes. An
  autocommit backfill past the limit is 54000 instead of XX000.
- **Added:** 40001 for an insert whose snapshot is older than the deletes the
  leader remembers, the refusal when no leader can be reached, what a read on
  another connection or node may miss, and what a connection must see after
  08007.
- **Unchanged:** a table without a primary key keeps every row, and its inserts
  never conflict with each other.

## How it is tested

Two and three databases in one process, over the package's in-process transport:

- a statement by text on an idle node, after another created its table;
- a `Parse` on the connection that has just created the table, before the node has
  received it;
- statements on a node whose own DDL has arrived and whose reply is withheld;
- inserts into one table without a primary key from three nodes at once, with
  restarts;
- a duplicate key taken on another node is 23505, not 40001;
- a lost reply to an `INSERT` into a table without a primary key, then a `SELECT`,
  then the `INSERT` again;
- a node restarted without its leader, and an `INSERT` as the leader returns;
- two statements that load another node's catalog version at once, one of them in
  a transaction that then runs DDL;
- `close()` during a commit that is waiting;
- the SQL isolation check (`scripts/sql_isolation_check.py`) with clients on
  every node.

## Open questions

- **SERIALIZABLE on a node that does not lead.** Keep today's 0A000, so that a
  client that needs the level connects to a leader that runs SQL? Or allow it on
  every node as described above, for one round trip to the leader at the start of
  each such transaction? Allowing it is recommended. If it is allowed, a test
  reads on one node after a commit on another returned, and must see it.

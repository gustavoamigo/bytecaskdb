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
| SERIALIZABLE is available. | It is refused, 0A000. The level is snapshot isolation (*Isolation on a cluster*). |
| A conflict is a concurrent commit on the same key. | The same, more often: a node can be behind, and an insert may be refused because the leader no longer remembers old deletes (`TooOld`). Both are 40001. |
| 08007 needs a failing disk. | Also when the leader dies, or stays out of reach, with a commit in flight. |
| A commit can skip its `fdatasync` (`SyncMode`). | Every commit is synced on the leader before it returns, and on its own node too unless the write could not reach it in time. `open` refuses the other modes. |
| A commit that returned is kept. | Replacing the leader by hand can lose it, if no node that counts in the replacement has it. *Replacing the leader by hand* in `bytecaskdb-cluster/docs/cluster_design.md` says what survives. A client of a server is not told. |
| A new snapshot sees every commit that returned. | It sees every commit of its own connection. Another connection, on this node or another, may be behind. |
| A new connection reads at once. | Its first read waits for statements of the node whose commit runs, or was refused and is run again, and until the node has what they and earlier ones committed. A `CREATE INDEX` that is run again can hold back new connections, or have them refused, for as long as it takes. On a node that stays further behind than the limit on these waits, a client that opens a connection for each statement can be refused every time; one that keeps its connection is served. |
| There is no leader to lose. | With none to reach, or a degraded one, a commit that writes is refused with nothing written. Reads go on, except on a node that has just started or has a commit of unknown outcome, on a connection whose own last commit, or what refused it, has not reached the node, and on a new connection while any commit that returned on the node has not reached it. Under write load most nodes have such a commit when a leader dies. |
| After 08007 and a reopen, a read shows whether the commit happened. | Once a healthy leader answers, a read on the same node shows it, on any connection, in a transaction begun after the error. On another node a missing row proves nothing: a driver that is given several hosts must not go to another one to find out. |

## Opening a database on a node

`Database::open` opens its own engine today. It gains a second form that takes one
that is already open, through an interface of the layer's own. The layer then
links nothing of the package, and an embedded user of one database sees no change.
The server connects the two. The interface has:

- **snapshot**, which every statement and transaction reads from. It is
  `Node::snapshot()`, so with failover a client sees only committed rows. It
  throws while a node that has just started has nothing to show. A first read
  waits for `catch_up()` there, so it comes after that. With failover the catalog
  is loaded from that first snapshot, and opening the database reads none;
- **the `DB`**, as `const`, asked for at each use because a node that is copied
  replaces it. For counters and the engine's state only: a row read there may be
  one that is later lost;
- **commit**, a `WritePlan` for an outcome, a position, and whether this node has
  reached it;
- **wait** and **catch up**, as `Node` has them, with a way to end both early;
- **can write**, for what is refused at the statement, such as DDL in a
  transaction;
- **the largest plan it takes**, which bounds what a DDL gathers;
- **vacuum**, since the node knows what other nodes need;
- **resume**, for a node whose disk write failed.

With failover the server offers its operator `hand_over`, `add_member` and
`remove_member`, what `stats()` shows, and a command that runs `Node::make_record`
while the server is stopped. Without it, it offers the `Node`'s
position, markers and `wait`, while it refuses statements too, and a command that
runs `Node::promote` on its directory while the server is stopped: replacing the
leader needs them.

With that form, `Database` does not close the engine, and runs no `AtInterval`
flusher, since every commit is synced.

How long a commit may wait is a `DatabaseOptions` value of its own, not the
statement's deadline: a statement timeout must not turn a commit into 08007.

The parts of the layer that only read take a `Snapshot` or a `const DB&`, so a
write that goes around the commit function does not compile.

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
  from 40001. The node waits for the leader's position before it reports a
  refusal, so the local engine holds the commit that won. If the wait ran out,
  the answer is 40001.
- **A conflict of an autocommit DDL is 40001.** Today a DDL that conflicts on
  every attempt throws a `std::runtime_error`, XX000. On one node only a write
  that raced a backfill can cause it. On a cluster any other node's DDL can.

## What a connection must see

**After an `Unknown`, and after a start, the node catches up first.** No
transaction or statement takes a new snapshot on it, on any connection, before a
`catch_up()` begun since has succeeded. The first one that needs a snapshot calls
it, and the others wait for that call. If it ends early, by its time or by a
cancel request, after the leader has answered, the node keeps the position, and
the next one waits for that. It does not count for an `Unknown` returned after
that `catch_up()` began: then the node asks again. Asked again every time, the
leader would give a newer one each time, and a node that is further behind than
the limit would refuse every read. Without the catch-up, a client could lose the
reply to an `INSERT`, read that the row is not there, and insert it again: the
table would hold both.

- *On any connection*, because a pool that drops a connection on 08007 hands out
  another one, often one that was already open.
- *After a start*, because the node may have been stopped with a commit in flight,
  and keeps no trace of it. The client saw its connection break, and reads on a
  new one to learn whether its row is there. Without failover, opening the
  database loads the catalog the node holds, and does not need the leader.
- *On the leader too*, after its own disk write failed: `resume()` may bring the
  write back.

A read on this node is then conclusive: the row is there, or it never will be.

**A position is kept per connection.** The server keeps it. An embedded caller
gets it with the result or the error, and gives it to its next call, also to a
database it has opened again.

- **A reply with `here = false`**, `Committed` or a refusal, leaves its position.
  The next new snapshot waits for it. For a commit, the write is not on this node
  yet. For a refusal, a retry before that would lose to the same commit again.
- **A commit that wrote nothing leaves nothing**, such as one after `SELECT … FOR
  UPDATE` alone. Its position is only where the leader was. Kept, it would refuse
  the connection's next read when the leader dies, and report a lost commit after a
  replacement.
- **A new connection**, before its first snapshot, waits for every statement of the
  node whose commit is running, or was refused and is run again, to end. Those that
  begin a commit later do not hold it back. Then it waits for the position of every
  commit that wrote something, has returned with `here = false` and that the node
  has not reached. The node keeps the highest such position until it has reached it,
  also when the connection that left it is gone. It ends with the node's process:
  the catch-up after a start covers it.
  Without this, a client whose connection broke during an `INSERT` could read on
  its new one that the row is not there, and insert it again.

  Two cases are not covered. What a new connection reads says nothing about a
  statement that had not reached its commit when the old one broke: it may commit
  after the read, as on one database, or before it and not be shown. And a
  connection that was already open waits for none of this, so the time a statement
  may take, with its waits, its commit and its retries, must be shorter than the
  client's socket timeout.

These are met before anything is bound outside an open transaction's snapshot, and
before a snapshot is pinned. So `Parse`, `Bind`, `Describe` and
`Database::prepare` wait too: a driver's `Parse` of an `INSERT` into the table its
connection has just created would otherwise be 42P01. `BEGIN` and `SET` bind
nothing and never wait. Once a transaction has its snapshot, its statements and a
`FETCH` do not wait.

How long these waits may take is a `DatabaseOptions` value too, on by default,
since a statement often has no deadline and DDL ignores it. An earlier deadline
ends them, and so do a cancel request, `close()`, and a stop of the server, which
calls `close()` only after its statements have returned. If a wait runs out, the
call is refused with an error of class 57: not 08, on which pools drop the
connection, and not 40001, on which drivers retry. `SELECT 1` is refused too.
Transactions that already have their snapshot go on. In the server such a wait
holds no worker: the session is queued again when the wait ends. Otherwise as many
waiting sessions as there are workers would stop all the others. A commit does
hold its worker, up to its own limit.

**If the wait for a position answers `OtherHistory`**, the leader was replaced,
and the position is dropped. If a commit left it, that commit is gone, since it
was only on the old leader's disk: the call is refused once, with 58000 and a
message that says so. If a refusal left it, the call goes on. If the catch-up left
it, the node asks again. Only an embedded caller can meet this, and the last case
not even then with the steps by hand, which restart every node. A server's
connections end when the operator restarts the nodes. A commit that the node had
reached, when it returned or since, leaves no position, so nobody is told if its
node did not count in the replacement.

### Reads on a node that cannot settle a commit

A node that has just started, or has a commit of unknown outcome, cannot settle it
without a leader. The leader may have applied the plan and gone before any node
received it, and nothing the other nodes hold shows that. Replacing the leader by
hand restarts every node, so default reads stop from its step 2 until the new
leader runs.

A client can ask for what the node holds:

```sql
BEGIN READ ONLY;
SET LOCAL bytecask.outdated_reads = on;
```

- The transaction waits for nothing, and leaves what the connection must wait for,
  as a new one too, to the next snapshot that does not ask. It may miss a commit
  that has returned or whose outcome is unknown, and may show one that a
  replacement of the leader then drops. **A row it does not show may exist**, so a
  client must not write because of it.
- The setting is taken only in a `READ ONLY` transaction, before its first query
  and with no savepoint open, else 25001. Neither it nor `READ ONLY` can be
  changed after. A savepoint would undo them and keep the snapshot: `RELEASE` and
  `ROLLBACK TO` bring back what was set before.
- So nothing the server writes is decided on that snapshot. DML, DDL and
  `FOR UPDATE` are 25006, and `DECLARE … WITH HOLD` is 0A000.
- It ends with the transaction. `SET` without `LOCAL`, a startup parameter and a
  server option are refused, and it is not reported to the client: a pool would
  hand the session to one that did not ask.
- An embedded caller sets it in `TransactionOptions`, with `read_only`.

Refusing the first write after such a read, or closing the connections that made
one, does not work: a client reads on one connection and writes on another.

With automatic failover there is no such mode, since any majority makes a leader.
The `SET` is refused with 0A000.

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

- **It is only ever replaced by a newer version**, by `pin()` and by a commit,
  comparing and replacing in one atomic step. A commit publishes its own only
  when the node has reached it. Otherwise the catalog would be ahead of the
  engine, and the next `pin()` would swap the older one back.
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
- The seed is the same one-step reverse scan, over the node's own range. An
  insert whose snapshot is older than the seed scans that snapshot too, and moves
  the counter past what it finds. A row deleted between the two would otherwise
  give the insert an id its snapshot still holds, which is 23505. One database has
  this fault today, after a reopen
  ([#979](https://github.com/gustavoamigo/bytecaskdb/pull/979)).
- The seed must hold every row this node wrote before a restart, also the ones it
  had not received when it stopped. The `catch_up()` that comes before the node's
  first snapshot (*What a connection must see*) brings them. It comes before the
  snapshot of every transaction that can write, so none of those is older than
  it.
- The count stops at the end of the range, not at the largest 64-bit integer:
  past it is the next node's range. An insert there is refused.
- **A number belongs to one node id for good.** A new node takes one that no node
  has used. A commit of a stopped node may still be on its way, and only that
  node's next session or a restart of the leader ends it.
- Two nodes given one number by mistake get conflicts and false duplicates, not
  lost rows.

A stored counter was rejected again, for the reasons in `catalog_design.md`
(*Tables without a primary key*), and one more: reserving ids would be a commit
to the leader in the middle of a statement.

## Isolation on a cluster

**A cluster supports snapshot isolation**, the layer's default level, on every
node. A transaction reads one snapshot of its node. Its commit is refused with
40001 if another transaction, on any node, changed a row it writes since that
snapshot. The snapshot may be older than the latest commit on another node. As
on one database, write skew is possible, and `SELECT … FOR UPDATE` prevents it
for the rows it reads.

**SERIALIZABLE is not supported.** It is refused on every node, the leader
included, so that a client gets the same answer wherever it connects: 0A000,
with the hint to use REPEATABLE READ. It needs a design of its own. That design
must at least cover a transaction that only reads: its node can be behind, so it
can miss a commit that has already returned, which SERIALIZABLE forbids and no
check at the leader catches.

A database opened without a cluster keeps SERIALIZABLE as it is today.

## Contract rows this changes

Each is named in the pull request that builds it:

- **DDL on a follower is 25006.** Narrowed to a follower that cannot commit.
- **08007.** Widened to a leader that cannot be asked.
- **A key taken by a concurrent commit is 23505.** Narrowed: 40001 when this node
  has not yet received the commit that took it.
- **FOR UPDATE on a follower fails at commit.** Narrowed to a follower that cannot
  commit.
- **SERIALIZABLE is 0A000 on a follower.** Widened to every node of a cluster.
- **`SyncMode`.** On a node, only `AtEveryCommit`.
- **A commit is on disk when it returns.** Narrowed: replacing the leader by hand
  can lose it, if no node that counts in the replacement has it.
- **The 1 GiB batch limit** of a statement's writes, a backfill and
  `CREATE TABLE AS`. Narrowed on a node to the largest plan it takes. An
  autocommit backfill past the limit is 54000 instead of XX000.
- **Added:** 40001 for an insert whose snapshot is older than the deletes the
  leader remembers, the refusal when no leader can be reached, the refusal of a
  read on a node that has not reached a leader since it started or since an 08007,
  on a connection that waits for its own last commit or for what refused it, or on
  a new one that waits for another's, 58000 for a commit that a replacement of the
  leader lost, what a read on another connection or node may miss, and
  `bytecask.outdated_reads`.
- **Unchanged:** a table without a primary key keeps every row, and its inserts
  never conflict with each other.

## How it is tested

The rules for what a connection must see, the catalog and the row ids were checked
as models before any code: *How the design was checked* in
`bytecaskdb-cluster/docs/cluster_design.md`.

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
- the same with the `SELECT` and the `INSERT` on another connection that was
  already open, on a new one opened while the commit runs, on a new one opened after
  it returned with `here = false`, and on the node stopped with the commit in flight
  and started again;
- an `INSERT` whose connection breaks during the commit and whose commit is then
  refused as `TooOld`: the new connection waits for the second attempt;
- a node restarted without its leader refuses a read, serves one that asks for
  outdated reads, refuses a write in that transaction, and takes an `INSERT` as
  the leader returns;
- `bytecask.outdated_reads` set while a savepoint is open is refused, and one
  taken after it brings back neither `READ WRITE` nor default reads;
- an `INSERT` into a table without a primary key, in a transaction whose snapshot
  holds a row deleted since;
- an `UPDATE` refused with `here = false`, then retried;
- a position kept across a replacement of the leader that lost the commit, left by
  a commit and left by a refusal;
- `SELECT … FOR UPDATE` and `COMMIT`, then a read after the leader died and after it
  was replaced: neither is refused;
- two statements that load another node's catalog version at once, one of them in
  a transaction that then runs DDL;
- `close()` during a commit that is waiting;
- a node that is further behind than the limit on waits, under load, after a
  restart: it refuses, then serves a read once it has what the first catch-up asked
  for;
- more sessions waiting before a snapshot than the server has workers: a session
  that has its snapshot goes on, and a cancel request ends each wait;
- SERIALIZABLE is refused on every node, at each place that can ask for it;
- the SQL isolation check (`scripts/sql_isolation_check.py`) with clients on
  every node, for snapshot isolation.

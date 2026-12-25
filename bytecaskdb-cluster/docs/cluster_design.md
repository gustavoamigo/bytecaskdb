# Cluster Design: Any Node Writes, One Leader Commits

Status: **proposed**. No code yet.

`bytecaskdb-cluster` is a library around the engine. Every node holds a full
copy of the database. Any node can build a `WritePlan` from its own snapshot
and commit it; the package sends the plan to the leader, which checks it and
gives it its place in the log. The node that sent it returns once it has
applied the write itself.

It works for any application of the engine: a key-value service, a job queue,
the SQL layer. It rests on two things the engine already
has: plans on a read point (`docs/bytecask_design.md`, *Checking a plan by its
read sequence*) and the replication primitives
(`docs/replication_primitives_design.md`). It is MIT and includes only
`include/bytecask.hpp`.

## What the package promises an application

- **One order of commits.** The leader commits every write. Every node applies
  the same log in the same order.
- **The same call everywhere.** `commit()` means the same on the leader and on
  any other node, with one difference: away from the leader a plan built from a
  `Snapshot` is checked by its read point, which refuses more (*How a plan
  crosses to the leader*).
- **Read your own writes.** When `commit()` returns `Committed` with
  `here = true`, every later read on that node sees the write.
- **Reads are a consistent prefix.** A node may be behind the leader. It never
  shows part of a plan, and never goes back.
- **An honest outcome.** A commit whose fate is not known is reported as
  `Unknown`, never as a conflict or a failure.

What it does not hide:

- **Commit latency.** A commit away from the leader waits for an `fdatasync` on
  the leader, the network, and an `fdatasync` on its own node.
- **Contention.** After a write to a key commits, another node can build a valid
  plan on that key only once it has ingested the write. Writers of one hot key
  belong on one node.
- **Moving between nodes.** A client that switches nodes may read older data,
  unless it carries a `Position` (*Positions*).
- **Losing the leader.** Writes stop until an operator names another
  (*Replacing the leader by hand*). Automatic failover is a separate design
  (*What automatic failover must do*).

## Isolation across nodes

A plan built from a snapshot gives **snapshot isolation** across the cluster: its
reads are one consistent state, and it is refused if a key it writes has changed
since. Guards work as they do on one node: a plan can also be refused if
something it only read has changed.

**Serializable transactions are not part of this design.** They need one of
their own. Guards alone do not give them, because a transaction that only reads
sends nothing to the leader, and its node may be behind.

## What scales with nodes, and what does not

Reads and the work of building plans scale: both run on the local copy.
Commits per second do not. Every node appends, syncs and applies every write,
and the leader's serial section still runs one commit at a time.

So the package helps an application that does much work per commit, or mostly
reads. It does not help one that is limited by small writes. The SQL layer on
one 16-thread host ran TPROC-C at 426,346 NOPM with the serial section 81–82%
busy ([#744](https://github.com/gustavoamigo/bytecaskdb/issues/744)). By
arithmetic, more nodes give that workload at most about 1.2 times as much on
that host, until a commit costs the leader less.

How fast a follower can `ingest` has not been measured. It is the other
ceiling, and the first step measures it (*Order of work*).

## The boundary between engine, package and application

| Concern | Owner |
|---|---|
| Checking and applying a plan, sequences, change markers, shipping a slice | engine, as today |
| Reading back a `WritePlan`'s operations and marker | engine: the one addition |
| Encoding a plan, sending it, its outcome, waiting for a position, the pull loop, retention, copying a database to a new node | package |
| When to retry, what a client is told, row ids, caches, when to vacuum, schema changes | application |
| Moving bytes between nodes, peer identity, encryption | `Transport`, an interface |
| Choosing the leader | the operator, in the configuration |

Rules that keep the package generic:

- **It writes no key of its own.** The engine reserves no key space: every byte
  string up to the key limit, the empty one included, is an application's key.
  A package key could collide with one, would appear in iterators, and would be
  removed by a wide `del_range`.
- **It keeps no state outside the data files.** What it knows about other nodes
  is in memory and safe to lose.
- **It calls nothing back.** An application that must react to changes waits on
  `durable_sequence()` and reads `changes_since`, or keeps a version key in its
  own data and reads it from the same snapshot, which cannot be out of step.
- **It has no words for tables, rows, statements or isolation levels.** The
  first program built on it is a plain key-value one.

## The public interface

A sketch. The header is `bytecaskdb-cluster/include/bytecask_cluster.hpp`,
C++20 and PIMPL, as `bytecask.hpp` is.

```cpp
namespace bytecask::cluster {

// A point in one history. `marker` is the history's marker at `sequence`.
struct Position {
  std::uint64_t sequence{0};
  ChangeMarker marker{};
};

enum class Outcome {
  Committed,
  Conflict,    // refused, nothing written
  TooOld,      // refused, nothing written; only a plan with a base
  NotApplied,  // no leader took it: nothing written, and nothing will be
  Unknown,     // applied once or not at all
};

struct CommitReply {
  Outcome outcome;
  // Committed: where the write is. Conflict, TooOld: a state of the leader
  // that holds what refused the plan. Otherwise empty.
  std::optional<Position> at;
  bool here{false};  // this node has reached `at`
};

struct NodeOptions {
  std::string id;
  std::string leader;                // the leader's id; this node's, or another
  std::vector<std::string> members;  // every node's id, the leader's included
  bool initialize{false};            // let the leader start from an empty directory
  std::size_t max_plan_bytes{std::size_t{64} << 20};
  bytecask::Options engine{};        // initial_mode is set by the Node
};

enum class NodeState { Leading, Following, NoLeader, Forked, Degraded };

class Node {
public:
  [[nodiscard]] static auto open(std::filesystem::path dir, NodeOptions,
                                 std::shared_ptr<Transport>) -> Node;
  void close();

  // Every read, snapshot and iterator. The same DB for the Node's life.
  [[nodiscard]] auto db() const -> const bytecask::DB&;

  // Always synced. Never sent twice. Throws std::invalid_argument, with
  // nothing written, for a plan over max_plan_bytes or the engine's limits.
  [[nodiscard]] auto commit(bytecask::WritePlan, std::chrono::milliseconds timeout)
      -> CommitReply;

  // Waits until this node holds `p`. OtherHistory: it never will.
  enum class Wait { Reached, TimedOut, OtherHistory };
  [[nodiscard]] auto wait(const Position& p, std::chrono::milliseconds timeout) const -> Wait;

  // Asks the leader where it is, and waits for it: this node then holds every
  // write acknowledged anywhere before the call. Empty on timeout, while the
  // leader is unreachable or degraded, or if this node has forked.
  [[nodiscard]] auto catch_up(std::chrono::milliseconds timeout) -> std::optional<Position>;

  // DB::vacuum, with retain_after lowered to what the members need.
  [[nodiscard]] auto vacuum(bytecask::VacuumOptions = {}) -> bool;
  void resume();  // DB::resume

  // One request from a peer the transport has authenticated: a peer can read
  // and write every key.
  [[nodiscard]] auto handle(BytesView request) -> Bytes;

  [[nodiscard]] auto position() const -> Position;
  [[nodiscard]] auto state() const -> NodeState;
  [[nodiscard]] auto stats() const -> std::map<std::string, std::int64_t>;
};

class Transport {
public:
  virtual ~Transport() = default;
  enum class Sent { Answered, NotSent, Lost };  // Lost: it may have arrived
  struct Answer { Sent sent; Bytes reply; };
  // Delivers a request at most once.
  virtual auto call(std::string_view node, BytesView request,
                    std::chrono::milliseconds timeout) -> Answer = 0;
};

}  // namespace bytecask::cluster
```

**`const DB&` is the guard.** Reads, snapshots, `changes_since` and
`durable_sequence` are `const` on `DB`. Every call that would break a cluster is
not: `put`, `apply_batch`, `vacuum`, `set_mode`, `ingest`. An application that
tries to write around the package does not compile.

**`put`, `del` and `del_range` are plans.** `p.put(k, v)` on a `WritePlan` with
no base is what `DB::put` commits, and it means the same through a `Node`: last
writer wins, in the leader's order. `del` is `ensure_present(k)` and `del(k)`; a
`Conflict` means the key was absent.

## How a plan crosses to the leader

**The engine addition.** `WritePlan` shows only its read sequence today, so
nothing outside the engine can encode one. It gains two `const` accessors: its
writes in order and its guards, as views into the plan, and the marker of its
base. The encoding stays in the package, as it does for slices. The leader
rebuilds the plan through `WritePlan`'s public calls with its own size limits,
so what arrives from the network passes the checks a local plan passes.

**The leader checks the sizes of its own plans too.** `apply_batch` checks only
the total size: a key or value is checked as the plan is built, against the
limits that plan was given. A plan built with larger ones would commit on the
leader and then be refused by every follower's `ingest`, for good. So `commit()`
checks every key and value against the node's `Options` before `apply_batch`,
and a cluster's limits are never lowered.

**The base becomes a read point.** A plan built from a `Snapshot` is sent as
that snapshot's `sequence()` and `marker()`. This is stricter in two ways:

- a key written and deleted again since, or absent and covered by a range
  delete since, counts as changed;
- a plan that needs deletes the leader no longer remembers is `TooOld`. Every
  insert of a new key needs them.

Both refuse a plan the leader itself would take, never the reverse. On the
leader a plan keeps the base it was built with.

**A plan with no base stays without one.** Adding a base would make a blind
write conflict on a hot key, and would check the application's guards against a
state newer than the one it read.

**What `TooOld` asks of the configuration.** The leader remembers deletes up to
`Options::max_delete_log_bytes`: about 33,000 of 30-byte keys at the default
4 MiB. A node whose snapshot is older than that window cannot insert. A leader
that takes many deletes needs a larger log, so the package counts `TooOld`
separately. A leader that has just opened remembers none, so plans in flight
across its restart may be refused once.

## Commit outcomes and lost replies

**On the leader**, `commit()` checks the plan's sizes and calls `apply_batch` with
`sync = true`.

**On another node:**

1. Encode the plan and send it.
2. The leader applies it with `sync = true` and answers with the outcome and a
   position.
3. The node waits until it has ingested that position, then returns.

Every write is synced because `changes_since` ships only durable entries. A
write made with `sync = false` would reach no other node until some later sync.

**Committed.** `at` is the write's sequence and the leader's marker there. The
node is there when its own `durable_sequence()` has reached the sequence *and*
its own marker at it is the same. The sequence alone is not enough: after a
leader is replaced, the same sequence can name another write. If the deadline
passes first, the reply is still `Committed`, with `here = false`: the outcome
is settled, and an error would invite the application to write it again. If the
markers differ, the history that held the write has been abandoned, and the
reply is `Unknown`. A plan that wrote nothing has no place in the log; `at` is
the leader's position after the check, and the call does not wait for it.

**Conflict and TooOld.** After the refusal the leader takes its position. The
node waits for it before returning, so a fresh snapshot holds what refused the
plan. Without the wait, a retry would start from the same old state and lose
again. `here = false` says the wait ran out.

**NotApplied.** The leader was not reachable, or refused to take the request.
Retrying is safe.

**An exception on the leader** does not say whether the write reached the file:
`DbDegraded` is thrown both before anything is written and after. So the rule
does not look at the exception. A leader that is degraded answers `NotApplied`
without calling `apply_batch`. Once it has called it, `std::invalid_argument`
means nothing was written, and anything else is `Unknown`, even if the engine is
healthy again by the time it is looked at.

**Unknown** is the outcome the package works to avoid. When a reply is lost, the
node asks what became of the request instead of sending the plan again:

- A node opens a **session** with the leader, named by a random id. Each plan
  carries the session and a request number. All threads of a node share one
  session, and replace it only when the leader refuses it.
- The leader keeps, in memory, the outcome of each request until the node
  says it has it.
- After a lost reply, the thread that sent the plan sends
  `SETTLE(session, request)`. If the leader has the outcome, it answers with it.
  If the request is running, it answers when it ends. If the request never
  arrived, the leader records that it must be refused if it does, and answers
  `NotApplied`.
- Letting go of an outcome does not let go of its number. The leader refuses a
  number it has settled or answered for as long as the session lasts: every one
  below a watermark, and the ones above it that are done. Otherwise a late copy
  could be applied after `NotApplied` was reported.
- Opening a session refuses the same node's earlier ones from that moment, and
  is answered once their running requests have ended.
- A session the leader does not know, or has ended, gets no new work: a plan in
  it is `NotApplied`, since a plan is sent once. A `SETTLE` in it is `Unknown`:
  the write may be in the log of a leader that restarted before it could answer.
  Either way no request of that session can still be applied.

`Unknown` is left for the cases where nobody can answer: the leader died or
stayed out of reach until the deadline, or `apply_batch` threw after the write
may have reached the file (`CONTRACT.md`, *A thrown write is unseen until
`resume()`, indeterminate after*). The application then has one rule: **after
`Unknown`, once `catch_up()` succeeds, a read on this node is conclusive.** The
write is there, or it never will be. This needs `catch_up()` to:

- run in an open session, opening one if the node has just started, which ends
  the sessions of its earlier process;
- settle first every request whose `commit()` has returned `Unknown`, and no
  other: a commit still running on another thread is not its business;
- send this node's position with the question, so that a node holding writes the
  leader never had is told it has forked, instead of reading them back;
- not succeed against a degraded leader, whose `resume()` may still bring the
  write back.

**Resending is the application's decision.** The package never does it.

- A plan on a read point cannot be applied twice: a second copy finds its own
  first write above its read point, or is too old.
- A plan built from a `Snapshot` and committed on the leader can: a key absent
  from the snapshot, written, and deleted by someone else looks unchanged.
- A plan with no base can: a blind `put` sent again would overwrite a newer
  value.

An application that needs exactly-once across a dead leader puts a key of its own
in the plan, `ensure_absent(id)` and `put(id)`, and looks for it.

## Positions, and reading from more than one node

A `Position` is 24 bytes of plain data. A client can carry one from node to
node, in a cookie or a session, and the node it reaches calls `wait()` before
reading. `wait()` compares the marker as well as the sequence, and answers
`OtherHistory` where a bare sequence would let the client miss its own write.

`catch_up()` is the stronger form: the read that follows sees every write
acknowledged on any node before the call. It costs a round trip and an ingest.

## Following the leader

Each node other than the leader runs one loop, Phase 2 of
`docs/replication_primitives_design.md`, over the transport:

- `PULL(position, max_bytes)` waits on the leader until there is something above
  the position, then returns one `changes_since` slice, which the node gives to
  `ingest`.
- The position in a pull is also the node's report of what it holds.
- The leader compares it with its own log first. A node ahead of the leader, or
  with another marker at that sequence, is told it has forked. The marker alone
  does not show it: a leader writes its marker with its first write, so until
  then a node ahead of it carries the same one.

**A forked node stops.** It holds writes its leader never had, and the engine
cannot take them back. The node closes its `DB`, so later reads throw
`DbClosed`; snapshots already taken stay readable. The operator removes the
directory and starts the node again. The package never deletes a database.

**Every node must take what the leader takes.** `ingest` applies the follower's
own key and value limits, so a node with smaller ones would refuse a slice
forever. A session, and a node's first pull, compare the limits, the list of
members and the protocol version, and a mismatch is refused.

## Vacuum and the entries a slow node still needs

A vacuum may drop a dead entry that a node has not pulled yet. That node would
then resume without an error and keep a deleted key for good (`CONTRACT.md`,
`changes_since`, *Complete and exactly once*). So vacuum runs through the
`Node` on every node, and the package lowers `retain_after`:

- **On the leader**, to the lowest position the other members have reported since
  it started. One that has not reported counts as 0, so nothing is dropped until
  every member has been heard from. This is what makes a leader restart safe
  without storing the positions.
- **On the other nodes**, to the value the leader sends with each slice, and 0
  before the first one.

The application decides when to vacuum, as today. A member that is gone holds
back vacuum on every node until the operator takes it out of `members`; disk use
grows meanwhile, and `stats()` shows the member and its position.

**A node outside `members` is refused**, whatever it asks for, and closes its `DB`
as a forked one does. It may still be running when it is removed, and nothing
holds back vacuum for it any more: its next pull would skip entries without an
error.

**A directory that was out of the cluster cannot come back.** A removed member's,
or one restored from a backup, may be below what the leader has vacuumed, and
nothing in it shows that. The node starts from an empty directory.

## Starting, adding and stopping nodes

- **The leader** opens in `Mode::Leader`. Its first write appends a change
  marker, as every leader's does. It refuses an empty directory unless
  `initialize` is set. Otherwise a leader that lost its disk would start a new,
  empty history, and every other node would be told it had forked.
- **Any other node** opens in `Mode::Follower`. With an empty directory it
  copies the database first. The leader takes a `create_manifest()` while no
  vacuum runs, and `Node::vacuum` returns `false` there until the copy ends,
  since a manifest's files must not be unlinked. The node fetches the files into
  a directory beside its own, syncs each file and the directory, renames it, and
  syncs the parent. Only then does it open the database and report a position.
  The engine does not sync them for it: it trusts a data file that has a hint. A
  copy that goes quiet is given up and starts again.
- **Adding or removing a node** changes `members` on every node: the leader is
  restarted first, then the others. A node and a leader whose lists differ refuse
  each other until both have the new one. Without that check, a follower that
  still lists a removed node, and has vacuumed past it on the leader's word,
  could be made leader and take the node back. A new member counts as 0 until its
  copy is done, so nothing it needs is dropped.
- **An application with files of its own** outside the engine copies them itself.

## Replacing the leader by hand

1. **Stop the old leader, and make sure it is stopped.** Two leaders accept
   different writes at the same sequences. If the old one is healthy, stop the
   application's writes first and wait until the node that will lead has reached
   its `position()`.
2. **Restart the nodes that were following it**, their configuration unchanged. A
   node may still be applying a slice when the leader stops; after a restart
   with no leader to pull from, no position moves.
3. **Read `position()` on each of them and take the highest sequence.** Leave out
   a node that was away since before the old leader took over: its sequence can
   be higher and belong to a history already abandoned. To check, call `wait()`
   on the node with the highest sequence for every other node's position. Each
   must answer `Reached`. `OtherHistory` means one of the two is on an abandoned
   history: leave out the one that was away, start it from an empty directory,
   and check again. The other direction proves nothing, since a node cannot
   judge a sequence it does not hold, and only times out.
4. **Restart every node with the chosen one as `leader`.**
5. **Start the old leader as a follower.** If it holds writes the new leader never
   got, it is told it has forked, and is copied again.

What survives:

- A commit that returned `here = true` on a node other than the leader is on two
  disks. It survives if that node is among those read in step 3.
- A commit made on the leader, or one that returned `here = false`, is on one
  disk until a follower pulls it. It is lost if the leader is replaced before
  then, even if the leader's disk is intact.

An application that needs every commit on two disks runs a leader that only
commits, a `Node` in a process that does nothing else, and counts `here = false`
as not there yet.

## What automatic failover must do

It is not part of this design. These are the conditions one must meet, because a
plausible version without them loses commits that were acknowledged.

**A majority must stop following the old leader before the new one is chosen.**
Three nodes, A leading. A loses contact with whatever chooses the leader, but C
still reaches A:

1. B and C both report position 10. B is chosen.
2. Before C hears of it, C pulls write 11 from A. A counts two of three copies
   and acknowledges 11.
3. B leads from 10 and writes its marker at 11. C and A have forked, and write
   11 is lost.

The order that prevents it: raise the term; have a majority promise to refuse
every lower term, each reporting its position with the promise; choose the best
of those reports. Step 2 above then fails, because C has promised.

**The best report is the one whose last marker is from the highest term, then the
highest sequence.** Sequence alone picks an old leader with a long tail that
nobody else has. So whatever chooses the leader records which term each marker
belongs to, and a leader registers its marker before any other node can receive
it. Registering it before the first acknowledgement is too late: a node could
report a marker whose term nobody knows, and be passed over with a write only it
still holds.

Also required:

- **Committed means on a majority**, a commit made on the leader included, and
  not before the leader's own marker is on one.
- **A leader confirms with a majority that it still leads before it answers
  `catch_up()`**, its own included, with a position taken before that round. One
  that was replaced and does not know it would otherwise answer with an old one.
- **Terms order leaders; markers do not.** A marker's id is random. It says
  whether two histories are the same, not which is newer.
- **The term is kept by whatever chooses the leader**, since a follower's
  engine accepts no write of its own and the package writes no key. A node that
  starts asks for the current term before it pulls or answers.
- **Reads stop at what a majority holds**, or a client can act on a write that
  is later lost. A held `Snapshot` at or below that position is enough.
- **A node that lost its data counts for nothing** until it has caught up.

## Costs per commit away from the leader

- **On disk:** one `fdatasync` on the leader, then one on the sending node.
  Commits in flight together share both.
- **On the wire:** the plan goes to the leader. The entries come back in a pull
  that is already waiting, so an idle cluster needs one round trip.
- **On the leader:** a range guard on a read point reads every key of the range,
  where a snapshot could skip what is unchanged. `handle()` blocks a thread per
  request in progress and per waiting pull.
- **Plan size:** a plan is held whole on both sides. `max_plan_bytes` bounds it,
  the same on every node, so that a plan does not depend on where it was built.

## What applications in this repository need

**The SQL layer** is the first one after the key-value program. Its commits go
through one function and its catalog is in the engine, so other nodes receive
schema changes with the data. Its changes are in
`bytecaskdb-sql-layer/docs/cluster_design.md`.

**The MariaDB plugin** is future work, with a design of its own. Until then it
must not write from two nodes: it counts hidden row ids in memory and writes
such a row without a check, so one node can overwrite another's.

**The language bindings.** Python can wrap a `Node`. Node.js needs `commit()` to
return a promise. WASM is out of scope: it has one thread and is built on the
engine's module, not on `bytecask.hpp`. Each must keep the five outcomes apart.

## How it is tested

The first tests need no network: several nodes in one process, over a
`Transport` that can delay, drop and lose replies.

- **Isolation.** `tests/elle/isolation_history.cpp` already runs a leader and
  two followers with lag, restarts and duplicate slices, but its clients write
  only on the leader, and it is built on the engine's module, whose types a
  `Node` does not take. A program on `bytecask.hpp` writes the same history
  format, with clients that write on every node through `commit()`, and
  `scripts/run_isolation_check.py` checks both. The whole history must be
  snapshot isolation. Plans that guard all they read are checked for write skew
  too, which shows that guards survive the crossing. The range workload, which
  refuses followers today, runs with them, since deletes and range guards are
  what a read point checks differently.
- **Outcomes.** Under lost replies, leader restarts and a small
  `max_delete_log_bytes`: a `NotApplied`, `Conflict` or `TooOld` plan never
  appears; a `Committed` one always does; after `Unknown`, what `catch_up()`
  then shows never changes.
- **No package keys.** Random binary keys, the empty key and full-range
  deletes; every node's keys are compared with a model of the writes.
- **Encoding.** A plan sent and rebuilt gets the outcome of the original, for
  each kind of guard. The decoder is fuzzed.
- **Retention.** Restart the leader with one member away, vacuum, bring the
  member back: it misses nothing. A removed member that keeps running is
  refused.
- **Late requests.** A plan delivered after its `SETTLE`, after a newer session,
  and after a restart of the node that sent it is never applied.
- **Replacing the leader.** A leader stopped while a follower applies its last
  slice, and a node that missed an earlier replacement: no commit that returned
  `here = true` on a follower is lost.

Mutations that must fail these: skip the origin's wait; compare the sequence
without the marker; send the plan's read sequence as the leader's current one;
drop the guards; report a lost reply as a conflict; ignore a silent member when
finding the lowest position; release a settled request's number.

## Order of work

1. **One process, no network.** The engine accessors, the encoding, `commit()`,
   the pull loop, the key-value test program and the Elle run. Two benchmarks:
   read-point plans through `apply_batch`, and `changes_since` with `ingest` on
   the same stream. They give the two ceilings; what follows depends on them.
2. **The network.** A TCP `Transport`, copying a database to a new node, and a
   program that runs a leader and nothing else.
3. **The SQL layer.**

Automatic failover has its own design, after step 2.

## Open questions

- **How nodes identify each other.** A peer can read and write every key, so the
  TCP transport needs authentication before it leaves a private network. TLS
  with a certificate per node is the usual answer, and brings a dependency.

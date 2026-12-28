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
  (*Replacing the leader automatically*).

## Isolation across nodes

A plan built from a snapshot gives **snapshot isolation** [1] across the cluster:
its reads are one consistent state, and it is refused if a key it writes has
changed since. Guards work as they do on one node: a plan can also be refused if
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
  std::size_t max_plan_bytes{std::size_t{64} << 20};
  bytecask::Options engine{};        // initial_mode is set by the Node
};

// Refused: the leader refused this node's configuration. stats() says why.
// Copying: only with automatic failover.
enum class NodeState { Leading, Following, NoLeader, Refused, Forked, Copying, Degraded };

class Node {
public:
  // Creates the database of a cluster's first leader, and returns. Throws if the
  // directory holds a data file. open() never creates one for a leader.
  static void initialize(std::filesystem::path dir, const NodeOptions&);
  // Starts a new history in this directory, serves nobody, and returns the
  // markers to save. For *Replacing the leader by hand*. Throws if the directory
  // holds no data file.
  [[nodiscard]] static auto promote(std::filesystem::path dir, const NodeOptions&)
      -> std::vector<ChangeMarker>;
  [[nodiscard]] static auto open(std::filesystem::path dir, NodeOptions,
                                 std::shared_ptr<Transport>) -> Node;
  void close();

  // For reads and as the base of a plan. Without failover, db()->snapshot().
  [[nodiscard]] auto snapshot() const -> bytecask::Snapshot;
  // The node's own database, in its latest state: iterators, changes_since,
  // counters. *What `snapshot()` and `db()` guarantee* says how they differ.
  [[nodiscard]] auto db() const -> std::shared_ptr<const bytecask::DB>;

  // Always synced. Never sent twice. Throws std::invalid_argument, with
  // nothing written, for a plan over max_plan_bytes or the engine's limits.
  [[nodiscard]] auto commit(bytecask::WritePlan, std::chrono::milliseconds timeout)
      -> CommitReply;

  // Waits until this node holds `p`. OtherHistory: it never will.
  enum class Wait { Reached, TimedOut, OtherHistory };
  // A stop ends it as the timeout does.
  [[nodiscard]] auto wait(const Position& p, std::chrono::milliseconds timeout,
                          std::stop_token = {}) const -> Wait;

  // Asks the leader where it is, and waits for it. It succeeds when this node has
  // reached `at`: it then holds every write acknowledged anywhere before the call.
  // With `here` false the timeout or a stop came first, and wait() for `at`
  // completes the call. `at` is empty if the leader gave no position: it is
  // unreachable or degraded, or this node has forked.
  struct CaughtUp { std::optional<Position> at; bool here{false}; };
  [[nodiscard]] auto catch_up(std::chrono::milliseconds timeout,
                              std::stop_token = {}) -> CaughtUp;

  // DB::vacuum, with retain_after lowered to what the members need.
  [[nodiscard]] auto vacuum(bytecask::VacuumOptions = {}) -> bool;
  void resume();  // DB::resume

  // One request from a peer that the transport vouches for: a peer can read and
  // write every key.
  [[nodiscard]] auto handle(BytesView request) -> Bytes;

  [[nodiscard]] auto position() const -> Position;
  // Every change marker in this node's log, oldest first.
  [[nodiscard]] auto markers() const -> std::vector<ChangeMarker>;
  [[nodiscard]] auto state() const -> NodeState;
  [[nodiscard]] auto stats() const -> std::map<std::string, std::int64_t>;
};

// Gives `handle` the requests of this cluster's nodes and of nobody else.
class Transport {
public:
  virtual ~Transport() = default;
  enum class Sent { Answered, NotSent, Lost };  // Lost: it may have arrived
  struct Answer { Sent sent; Bytes reply; };
  // Delivers a request at most once, and returns the reply to that very request.
  virtual auto call(std::string_view node, BytesView request,
                    std::chrono::milliseconds timeout) -> Answer = 0;
};

}  // namespace bytecask::cluster
```

**`const DB` is the guard.** Reads, snapshots, `changes_since` and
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

**The leader checks the history of its own plans too.** The engine compares a
snapshot with its state by sequence alone. An application can still hold a
snapshot of a database that this node has since replaced, and there the same
sequence may be another write: the plan would pass as if nothing had changed. So
`commit()` compares the base's sequence and marker with the leader's log before
`apply_batch`, and answers `TooOld` if they differ. With failover, *Becoming the
leader* in `failover_design.md` makes sure that no other leader comes between the
two.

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
- **A node opens one session at a time.** The other threads wait for the answer,
  and no plan is sent in a session before its `OPEN` is answered. An `OPEN` that
  got no answer is not sent again: the next one has a new id.
- **An `OPEN` names the session it replaces**, or none. If the leader has another
  one open for that node, it refuses and answers with that one's id, and the
  node opens again, naming it. Without this, an `OPEN` that was given up and
  arrives late would end the session in use, and a leader that knows an outcome
  would answer `Unknown`. A node that has just started names none, so it may
  need a second round trip.
- The leader keeps, in memory, the outcome of each request until the lowest number
  the node sends has passed it.
- After a lost reply, the thread that sent the plan sends
  `SETTLE(session, request)`. If the leader has the outcome, it answers with it.
  If the request is running, it answers when it ends. If the request never
  arrived, the leader records that it must be refused if it does, and answers
  `NotApplied`.
- Letting go of an outcome does not let go of its number. The leader refuses a
  plan whose number is running, or that it has settled or answered, for as long as
  the session lasts. Otherwise a late copy could be applied after `NotApplied` was
  reported.
- **What the leader remembers is bounded.** Every plan and `SETTLE` carries the
  lowest number in its session whose `commit()` is still running, or the next one
  to be used. Requests arrive in any order, so the leader goes by the highest such
  number it has received in that session. It refuses every plan below it, and
  forgets the numbers and outcomes there. A `SETTLE` for a request that is running
  waits for it, also below that number. One for an outcome already let go of is
  `Unknown`.
- Opening a session refuses the same node's earlier ones from that moment, and
  is answered once their running requests have ended.
- A session the leader does not know, or has ended, gets no new work: a plan in
  it is `NotApplied`, since a plan is sent once. A `SETTLE` in it is `Unknown`:
  the write may be in the log of a leader that restarted before it could answer.
  No request of that session can start any more. One that was running when the
  session was ended may still be applied, but not after the `OPEN` that ended it
  is answered. The exception is a write whose `apply_batch` threw: a later
  `resume()` may bring it back, which is why `catch_up()` does not succeed
  against a degraded leader.

`Unknown` is left for the cases where nobody can answer: the leader died, was
replaced, or did not answer before the deadline, or `apply_batch` threw and the
write may have reached the file (`CONTRACT.md`, *A thrown write is unseen until
`resume()`, indeterminate after*). The application then has one rule: **after
`Unknown`, once a `catch_up()` called after it succeeds, a read on this node is
conclusive.** The write is there, or it never will be. A `catch_up()` that was
already running when `commit()` returned does not count: it may have its position
from before the write. **A process that has just started counts as one after an
`Unknown`**: it may have been stopped with a commit in flight. This needs
`catch_up()` to:

- run in an open session, opening one if the node has just started, which ends
  the sessions of its earlier process. The leader refuses the question in a
  session that is not open;
- settle first every request whose `commit()` has returned `Unknown`, and no
  other: a commit still running on another thread is not its business;
- send this node's position with the question, so that a node holding writes the
  leader never had is told it has forked, instead of reading them back;
- not succeed against a degraded leader, whose `resume()` may still bring the
  write back. The leader checks that it is healthy first, and takes its position
  after. In the other order, a `resume()` in between brings back a write that the
  position does not have.

**Resending is the application's decision.** The package never does it.

- A plan on a read point cannot be applied twice: a second copy finds its own
  first write above its read point, or is too old.
- A plan built from a `Snapshot` and committed on the leader can: a key absent
  from the snapshot, written, and deleted by someone else looks unchanged.
- A plan with no base can: a blind `put` sent again would overwrite a newer
  value.

An application that needs exactly-once across a dead leader puts a key of its own
in the plan, `ensure_absent(id)` and `put(id)`, and looks for it.

## What `snapshot()` and `db()` guarantee

Both can be used on every node, with failover or without. They promise different
things:

| | Without failover | With failover (`failover_design.md`) |
|---|---|---|
| `snapshot()` | the node's latest state | only committed writes: no failover loses what it shows, and it never goes back. It throws while the node has nothing to show, as after a restart |
| `db()` | the node's latest state | the node's latest state, which may hold writes that are not committed. A failover can lose them |
| The `DB` that `db()` returned | the same one for the `Node`'s life | replaced when the node is copied. The old one then throws `DbClosed`, and `db()` returns the new one |

- **A committed write can be seen; there is no other read level.** Use
  `snapshot()` for anything a client acts on.
- **A state read through `db()` can be checked later.** The `sequence()` and
  `marker()` of a snapshot are a `Position`. When `wait()` for it returns
  `Reached`, all that the snapshot holds is committed, and so is every change that
  `changes_since` of the same `DB` gave for it. `OtherHistory` means that its last
  entries are lost.
- **A plan may be built on either.** If it is `Committed`, so is everything it
  read: the leader has checked that its base is in the same log, before the plan.
- Snapshots, iterators and values already taken stay readable after a `DbClosed`.

Replacing the leader by hand can lose writes that both have shown. *Replacing the
leader by hand* says which.

## Positions, and reading from more than one node

A `Position` is 24 bytes of plain data. A client can carry one from node to
node, in a cookie or a session, and the node it reaches calls `wait()` before
reading. `wait()` compares the marker as well as the sequence, and answers
`OtherHistory` where a bare sequence would let the client miss its own write.

`catch_up()` is the stronger form: the read that follows sees every write
acknowledged on any node before the call. It costs a round trip and an ingest. A
caller that runs out of time keeps the position it got and goes on with `wait()`.
Calling `catch_up()` again asks for a newer position each time, and a node that is
further behind than the timeout would never reach one.

## Following the leader

Each node other than the leader runs one loop, Phase 2 of
`docs/replication_primitives_design.md`, over the transport:

- `PULL(position, max_bytes)` waits on the leader until there is something above
  the position, then returns one `changes_since` slice, which the node gives to
  `ingest`.
- The position is the node's `durable_sequence()` and its marker there. It must
  be durable, because it is also the node's report of what it holds, and vacuum
  rests on it.
- The leader compares it with its own log first. A node ahead of the leader, or
  with another marker at that sequence, is told it has forked.
- **A pull the leader refuses is not a report.** The position of a forked node,
  or of one whose configuration differs, says nothing about what it holds of the
  leader's history. Counting it, if it still counted after the node has been copied
  again, would let a vacuum drop entries the node needs.
- **A pull below what the same member has already reported is refused.** A
  member's durable position does not go back, so this is another process under the
  same id, and a vacuum may already have dropped what it asks for. The node that is
  refused stops as a forked one does. The report is the position in the pull, not
  the end of the slice sent. A member that is copied again counts as new.

**Only the leader answers.** A node that does not lead answers every request, a
copy of the database included, with "not the leader". For a plan that is
`NotApplied`. For a `SETTLE` it is `Unknown`, since the node may have applied the
plan while it led. A node that was down while the leader was replaced still names
the old one in its configuration. If that one, now a follower, answered it,
`catch_up()` would return a follower's position.

**A forked node stops.** It holds writes its leader never had, and the engine
cannot take them back. The node closes its `DB`, so later reads throw
`DbClosed`; snapshots already taken stay readable. The operator removes the
directory and starts the node again. The package never deletes a database.

**Every node must take what the leader takes.** `ingest` applies the follower's
own key and value limits, so a node with smaller ones would refuse a slice
forever. Every `OPEN` and every pull carries the limits, a digest of the list of
members, and the protocol version. The leader refuses a node whose limits are
lower than its own, whose list differs, or whose version it does not speak. Limits
that are raised are raised on the followers first.

## Vacuum and the entries a slow node still needs

A vacuum may drop a dead entry that a node has not pulled yet. That node would
then resume without an error and keep a deleted key for good (`CONTRACT.md`,
`changes_since`, *Complete and exactly once*). So vacuum runs through the
`Node` on every node, and the package lowers `retain_after`:

- **On the leader**, to the lowest position the other members have reported since
  it started, in pulls it accepted. One that has not reported counts as 0, so
  nothing is dropped until every member has been heard from. This is what makes a
  leader restart safe without storing the positions.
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

- **An id belongs to one running process.** When a machine is replaced under the
  same id, the old one is stopped for good first. Two processes under one id end
  each other's sessions, and the leader takes the report of one for the other's.
  It cannot always tell: after its own restart it knows no earlier report.
- **The leader** opens in `Mode::Follower` and calls `set_mode(Mode::Leader)`
  before it answers anyone, itself included. That makes its change marker durable
  at once. If it fails, `open` throws: a leader that cannot write is found out at
  its start, not at its first commit.
- **The marker must take the sequence right after the node's position.** A fork is
  found by comparing markers at a node's own position. With a sequence left out
  before the marker, a node that ends there with a write of its own would look like
  one that is only behind. The engine leaves none out today, but `CONTRACT.md`
  calls gaps normal. It gains a row: a promotion's marker is at
  `durable_sequence()` + 1.
- **The first leader's database is made by `Node::initialize`**, once, by the
  operator. A leader refuses to open a directory with no data file in it.
  Otherwise one that lost its disk would start a new, empty history, and every
  other node would be told it had forked. This is a call and not an option,
  because an option would still be in the configuration on the day the disk is
  lost.
- **Any other node** opens in `Mode::Follower`. With an empty directory it
  copies the database first. The leader takes a `create_manifest()` while no
  vacuum runs, and `Node::vacuum` returns `false` there until the copy ends,
  since a manifest's files must not be unlinked. The node fetches the files into
  a directory beside its own, syncs each file and the directory, renames it, and
  syncs the parent. Only then does it open the database and report a position.
  The engine does not sync them for it: it trusts a data file that has a hint. A
  copy that goes quiet is given up and starts again.
- **Adding or removing a node** changes `members` on every node. Any order is
  safe; restarting the leader first keeps the others refused for the shortest
  time. A node and a leader whose lists differ refuse each other until both have
  the new one. Without that check, a follower that still lists a removed node, and
  has vacuumed past it on the leader's word, could be made leader and take the
  node back. A new member counts as 0 until its copy is done, so nothing it needs
  is dropped. Going back to an older list is a removal: the node it leaves out
  starts from an empty directory if it is ever added again.
- **An application with files of its own** outside the engine copies them itself.

## Replacing the leader by hand

The operator keeps one thing besides the configuration: the **list of markers**,
which `Node::promote` returned for the last node that was made leader this way. It
names every point where that node's history began again. It is empty until the first
replacement.

1. **Stop the old leader, and make sure that it is stopped and does not lead
   again.** Its own configuration still names it, and two leaders accept different
   writes at the same sequences. Until step 5 gives it the new one, start it only
   to read it, as a follower. If the old one is healthy, stop the application's
   writes first and wait until the node that will lead has reached its
   `position()`.
2. **Restart the nodes that were following it**, their configuration unchanged. A
   node may still be applying a slice when the leader stops; after a restart
   with no leader to pull from, no position moves.
3. **Find the nodes that count, and take the one with the highest `position()`.**
   A node that was away may hold writes of a leader that was replaced without
   them, and its sequence can be the highest. So ask each node, for every marker
   in the list, to `wait()` for the position `{marker.since_sequence, marker}`.
   One that answers `OtherHistory` is on an abandoned history and does not count.
   `TimedOut` means that the node ends before that marker. It counts if its
   `position().marker` is the last marker of the list at or below its position, or
   if both have none there. Otherwise it is on an abandoned history too. A node
   with a note from step 4 still counts, and is not asked. Remove no directory
   yet.

   Then check the list: `wait()` on the chosen node for the position of every
   other node that counts. If one answers `OtherHistory`:
   - If one of the two has a note, leave that one out. It holds nothing that the
     other lacks. If both have, leave out the one whose first note has the lower
     sequence.
   - Otherwise the list is not the last leader's. The answer does not say which of
     the two was away, and leaving out the wrong one loses commits, so the operator
     must find out before going on. The check does not find every wrong list.

   If no node counts, and none that does will come back, only abandoned histories
   are left. Promote a node of one of them, also one that was taken out of
   `members`, which then names it again: what was committed since is gone, and a
   write shown absent may come back. That node gets no note in step 4: a node that
   counts may still come back or be repaired, and must be chosen then.
4. **Note the chosen node and its `position()`, promote it, and replace the list
   with what that returns.** `Node::promote` writes the marker that starts its
   history, and serves nobody. It throws if the directory holds no data file: an
   empty history would make every other node throw its own away. A marker that is
   not in the new list belongs to a history nobody follows any more. Left in the
   list, it would rule out every good node next time.

   **Save the list before step 5**, and drop all notes when it is saved. A node
   whose directory is removed loses its note too. Until then nobody has followed
   this node, and the old list still holds. If the promotion fails or the list is
   lost, promote the node again. A promotion that throws may have written its
   marker, so its note stays. If the node cannot be promoted, it does not count
   until it can be, even if it can be read: go back to step 3 with the old list
   and the other nodes. What only that node holds is lost then, so repair it first
   if you can.
5. **Start every node with the new `leader`**, the chosen node first and the old
   leader too, as a follower. If the old leader holds writes the new one never
   got, it is told it has forked, and is copied again. So is one that nobody
   pulled from, for its marker alone. If the chosen node cannot be started as
   leader, or the others cannot reach it, go back to step 1 with the new list; it
   does not count until that is repaired. A node that was asked in step 3 and did
   not count starts from an empty directory. Copy one node after another: until a
   copy is complete, the new leader's disk may be the only one. An old leader that
   will not come back can be taken out of `members` here. It does not count from
   then on.

These calls are made in the process that holds the `Node`. A program built on one
must offer its operator `position()`, `markers()` and `wait()`, also while no
leader can be reached, and `Node::promote` while the node is not open.

What survives:

- A commit that returned `here = true` on a node other than the leader is on two
  disks. It survives if that node counts in step 3. After that it is on the new
  leader's disk. Until a follower has reached the position the new leader started
  at, another replacement can lose it, even while an earlier leader that holds it
  is up: that one is left out for its own marker.
- A commit made on the leader, or one that returned `here = false`, is on one
  disk until a follower pulls it. It is lost if the leader is replaced before
  then, even if the leader's disk is intact.

An application that needs every commit on two disks runs a leader that only
commits, a `Node` in a process that does nothing else, and counts `here = false`
as not there yet.

## Replacing the leader automatically

It is a separate design, `bytecaskdb-cluster/docs/failover_design.md`, because
naming another leader is not enough: a commit must be on a majority before it is
acknowledged, and a majority must stop following the old leader before the new
one is chosen. **An orchestrator that only picks a leader and restarts nodes must
follow *Replacing the leader by hand***, step 1 included. Anything less loses
commits that were acknowledged.

## What the transport must guarantee

- **Only nodes of this cluster reach `handle`.** A peer can read and write every
  key, and what it says of its position is believed. The package checks no
  identity: it is the transport's part, and can be left to what is around it, such
  as a service mesh or a private network. To know that the peer belongs to this
  cluster is enough, since its nodes trust each other. An id is a node's own word,
  and a wrong one is the mistake of *Starting, adding and stopping nodes*: two
  processes under one id.
- **A request arrives at most once, or never.** A request that is refused for its
  identity is one that never arrived, so a certificate that has run out stops
  commits and loses none. What sits between two nodes must not repeat a request on
  its own, as proxies for HTTP do.
- **A reply is the answer to that request.** A late reply to an earlier one is
  dropped. Otherwise a node could take an old copy for the one it asked for.
- **A link works in both directions or in none.** If the answers of a peer do not
  arrive, the requests to it do not either. A leader counts who asks it.
- **It turns an id into an address.** The package knows ids only, so a node may
  move.

The TCP transport of this package does all but the first, and is for a network that
does that. One with TLS is another `Transport`, and changes nothing in this
design.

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

## How the design was checked

Before any code, the rules in this document, in `failover_design.md` and in
`bytecaskdb-sql-layer/docs/cluster_design.md` were written as models in P [3] and
checked. `bytecaskdb-cluster/model-check/README.md` says what each model covers,
which rule each check is about, and how to run them. Three kinds of evidence are
kept apart there, because they do not say the same:

- **Proven for any size**, by induction [4, 5]. With one leader that is not
  replaced, and with lost and late messages and restarts: a commit answered
  `Committed` is applied, one answered `NotApplied`, `Conflict` or `TooOld` never
  is, none is applied twice, and after `Unknown` the position of a later
  `catch_up()` settles whether the write is there. Under failover: every later
  leader has every acknowledged commit, also while members are added and removed.
  Nothing else is proven: not what a read shows, not vacuum, not the operator's
  steps, and not that a call ever returns.
- **Checked in every order, for a small cluster**: the other rules, with three
  nodes most often, five at the most, and a few commits, crashes and lost disks.
  Some checks start after a fixed series of steps. A failure that needs more than
  that would not be found. Timeouts have a model of their own, which counts time and
  leaves out what is stored. Each model lists what it leaves out, such as the size
  limits.
- **Sampled**: a few larger cases, with more commits and failures. Samples find
  mistakes and prove nothing.

For failover there was a fourth: a simulation, written from the text alone by an
author who had not seen the models. It ran random failures on up to six nodes, and
found mistakes in the operator's steps that the models had left out. It is not
kept.

The rules in the models were also taken out, one at a time, to see that a check
fails. Where none does, the model says so. The checks are about this text, not
about code: the tests below are still needed. The models assume what the engine
guarantees in `CONTRACT.md`, and the one row it has yet to gain, for the sequence
of a promotion's marker.

## How it is tested

The first tests need no network: several nodes in one process, over a
`Transport` that can delay, drop and lose replies.

- **Isolation.** `tests/elle/isolation_history.cpp` already runs a leader and two
  followers with lag, restarts and duplicate slices, but its clients write only on
  the leader, and it is built on the engine's module, whose types a `Node` does
  not take. A program on `bytecask.hpp` writes the same history format, with
  clients that write on every node through `commit()`, and
  `scripts/run_isolation_check.py` checks both with Elle [2]. The whole history
  must be snapshot isolation. Plans that guard all they read are checked for write
  skew too, which shows that guards survive the crossing. The range workload,
  which refuses followers today, runs with them, since deletes and range guards
  are what a read point checks differently.
- **Outcomes.** Under lost replies, leader restarts and a small
  `max_delete_log_bytes`: a `NotApplied`, `Conflict` or `TooOld` plan never
  appears; a `Committed` one always does; after `Unknown`, what a `catch_up()`
  called after it shows never changes, also when that call ran out of time and
  `wait()` completed it.
- **No package keys.** Random binary keys, the empty key and full-range
  deletes; every node's keys are compared with a model of the writes.
- **Encoding.** A plan sent and rebuilt gets the outcome of the original, for
  each kind of guard. The decoder is fuzzed.
- **What a read holds.** A plan on a snapshot of a database the node has since
  replaced, committed on that node while it leads, is `TooOld`, also when the new
  log has another write of the same key at the same sequence. A `DB` from `db()`
  throws `DbClosed` after that, and what was taken from it stays readable.
- **Retention.** Restart the leader with one member away, vacuum, bring the
  member back: it misses nothing. A removed member that keeps running is
  refused.
- **Late requests.** A plan delivered after its `SETTLE`, after a newer session,
  and after a restart of the node that sent it is never applied. An `OPEN`
  delivered after a later one ends nothing, and a lost reply is still settled.
- **Replacing the leader.** A leader stopped while a follower applies its last
  slice, a node that missed an earlier replacement, a leader replaced before it
  wrote anything, a node lost between its promotion and the saving of the list,
  one promoted twice, and a leader lost before any node pulled from it: no
  commit that returned `here = true` on a follower that counted is lost, a write
  that `catch_up()` showed absent does not come back, and every good node still
  counts.
- **Members.** A node added while the leader dies, and a node that starts with an
  old configuration.

Mutations that must fail these: skip the origin's wait; compare the sequence
without the marker; send the plan's read sequence as the leader's current one;
take a plan on the leader without comparing its base's marker; drop the guards;
report a lost reply as a conflict; ignore a silent member when finding the lowest
position; count the position of a refused pull, also after the node has been
copied again; accept a pull below the member's report; leave a sequence out before
a promotion's marker; let a promoted node serve before its list is saved; release
a settled request's number; send an `OPEN` again; send a plan before its `OPEN` is
answered; answer an `OPEN` while a request of the session it ended still runs;
accept an `OPEN` whatever session it names; let two threads open a session at
once; let a late request lower the lowest number; answer a `SETTLE` below the
lowest number without waiting for a request that is running; take the leader's
position before checking its health; promote an empty directory; keep a promoted
node that differs from another; throw the old list away at the promotion; note a
node of an abandoned history; go back to the old list when the new leader cannot
be started; choose a node again that cannot be promoted; keep the marker of an
abandoned leader in the list; list only the last marker; count every node that
ends before a listed marker; let a node that does not lead answer.

## Order of work

1. **One process, no network.** The engine accessors, the encoding, `commit()`,
   the pull loop, the key-value test program and the Elle run. Two benchmarks:
   read-point plans through `apply_batch`, and `changes_since` with `ingest` on
   the same stream. They give the two ceilings; what follows depends on them.
2. **The network.** A TCP `Transport`, copying a database to a new node, and a
   program that runs a leader and nothing else.
3. **The SQL layer.**

Automatic failover (`failover_design.md`) comes after step 2.

## References

1. H. Berenson, P. Bernstein, J. Gray, J. Melton, E. O'Neil, P. O'Neil. [A
   Critique of ANSI SQL Isolation Levels](https://arxiv.org/abs/cs/0701157).
   SIGMOD 1995. Snapshot isolation, and write skew.
2. K. Kingsbury, P. Alvaro. [Elle: Inferring Isolation Anomalies from
   Experimental Observations](https://www.vldb.org/pvldb/vol14/p268-alvaro.pdf).
   PVLDB 14(3), 2021.
3. A. Desai, V. Gupta, E. Jackson, S. Qadeer, S. Rajamani, D. Zufferey. P: Safe
   Asynchronous Event-Driven Programming. PLDI 2013. The language of the models,
   with its [checker, PEx and PVerifier](https://p-org.github.io/P/).
4. F. Mora, A. Desai, E. Polgreen, S. Seshia. [Message Chains for Distributed
   System Verification](https://doi.org/10.1145/3622876). OOPSLA 2023. Proofs of P
   programs.
5. E. Polgreen et al. [UCLID5: Multi-Modal Formal Modeling, Verification, and
   Synthesis](https://arxiv.org/abs/2208.03699). CAV 2022. What PVerifier proves
   with.

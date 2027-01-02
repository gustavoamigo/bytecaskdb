# Cluster Design: Any Node Writes, One Leader Commits

Status: **design, approved by the owner on 2026-12-30** (#981). Being built:
`implementation_design.md` says how the code is divided, and how much of it exists.

`bytecaskdb-cluster` is a library around the engine. Every node holds a full
copy of the database. Any node can build a `WritePlan` from its own snapshot
and commit it; the package sends the plan to the leader, which validates it,
orders it, and acknowledges it at the requested durability level:
**`Ack::Caller` (default)** — synced on the leader and the calling node for
low-latency, locally consistent sessions — or **`Ack::Majority`** — synced on a
majority of voting members so no failover can undo it.

It works for any application of the engine: a key-value service, a job queue,
the SQL layer. It rests on two things the engine already has: plans on a read
point (`docs/bytecask_design.md`, *Checking a plan by its read sequence*) and
the replication primitives (`docs/replication_primitives_design.md`), plus a
small set of engine additions listed under *What the design rests on*. It is
MIT and includes only `include/bytecask.hpp`.

**Automatic failover is the only mode.** Every cluster uses a small external
compare-and-swap store (`TermStore`, such as etcd or Kubernetes) to hold the
term, the current leader, the registered markers and the voting member list
(typically 3 or 5 nodes; non-voting read replicas for >5-node read scaling are
a non-breaking v2 extension). A 1-node cluster in development or tests uses a
1-member `TermRecord`. A cluster with three or more voting nodes tolerates
losing any minority without losing any majority-committed write.

**Safety and liveness are split** (Vertical Paxos [4]):

- **`Node` owns safety only.** It enforces terms on every message, promises
  terms, confirms terms, replicates slices, commits on a majority, settles
  outcomes, copies abandoned nodes, drains for handover, and changes members
  one at a time. It runs no leader-election timers or peer failure detection.
- **One stateless external controller owns liveness.** It watches `TermRecord`,
  probes nodes directly, and drives `Raise -> PROMISE -> Name`, `hand_over`,
  `add_member`, and `remove_member`. Even if two controllers overlap briefly,
  `Node` and `TermStore` CAS preserve 100% of safety; if the controller
  crashes, a healthy cluster keeps serving reads and commits uninterrupted.

## What the package promises an application

- **One order of commits.** One leader commits writes per term. Every node
  applies the same log in the same order.
- **Selectable commit durability (`Ack::Caller` default, `Ack::Majority` opt-in).**
  - `Ack::Caller` (default): synced on the leader and the calling node (2
    durable copies when called from a follower with `here = true`, 1 local sync
    when called on the leader or when `here = false`), immediately visible in
    the calling node's local `db()->snapshot()`. A failover may lose it: see
    *What an `Ack::Caller` commit survives*.
  - `Ack::Majority`: acknowledged only once a majority of voting members holds
    the write and the leader's own marker. Every later leader has every
    majority-committed write, and any later `Ack::Majority` write automatically
    promotes all earlier `Ack::Caller` writes in the log to majority-committed.
- **The same call everywhere.** `commit()` means the same on the leader and on
  any other node, with one difference: away from the leader a plan built from a
  `Snapshot` is checked by its read point, which refuses more (*How a plan
  crosses to the leader*).
- **Read your own writes.** When `commit()` returns `Committed` with
  `here = true`, every later `snapshot()` (for `Ack::Majority`) sees the write,
  and every later `db()->snapshot()` (for `Ack::Caller`) sees the write until a
  failover undoes it.
- **Committed reads never roll back.** `node.snapshot()` shows only
  majority-committed writes, never shows part of a plan, and never goes back.
  `node.db()->snapshot()` exposes the latest local durable state (including
  `Ack::Caller` writes synced here).
- **An honest outcome.** A commit whose fate is not known is reported as
  `Unknown`, never as a conflict or a failure.

What it does not hide:

- **Commit latency.** Under `Ack::Caller`, a commit waits for `fdatasync` on
  the leader and (when called from a follower) on the calling follower — never
  on other followers. Under `Ack::Majority`, it waits for `fdatasync` on a
  majority of voting members and for the sending node to show it.
- **Contention.** After a write to a key commits, another node can build a valid
  plan on that key only once it has ingested the write. Writers of one hot key
  belong on one node.
- **Moving between nodes.** A client that switches nodes may read older data,
  unless it carries a `Position` (*Positions, and reading from more than one
  node*).
- **No majority, no new majority commits or failovers.** If fewer than a
  majority of voting members are up and reachable, `Ack::Majority` commits and
  elections wait until a majority returns (and `Ack::Caller` commits cap at
  `max_uncommitted_writes` / `max_uncommitted_bytes` above
  `max(committed, leader_marker_seq)`). Nothing majority-committed is ever
  lost.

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

**Voting cluster size is 3 or 5 nodes.** Because elections, `Ack::Majority`
commits, and `catch_up()` require a majority of `TermRecord::members` (so the
commit quorum intersects every future election quorum), `members` stays small
(3 or 5 voting nodes, quorum 2 or 3). The `32,767` ceiling on
`TermRecord::next_node_number` is the *lifetime* slot budget across node
replacements, not a simultaneous voting quorum size. Scaling reads beyond 5
nodes uses non-voting read replicas (learners) — a non-breaking v2 extension
that leaves voting `members` at 3 or 5.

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
| Checking and applying a plan (including snapshot history check), sequences, change markers, shipping a slice | engine, as today |
| `WritePlan` read-back accessors, `DB::markers()`, post-`sync()` unit-boundary snapshots in `ingest()`, `DB::vacuum(committed_snap)` + V02 `.data` header `vacuum_floor`, and offline `DB::truncate_after()` | engine: 5 additions (*What the design rests on*) |
| Encoding a plan, sending it, its outcome, waiting for a position, terms, promises, confirmations, majority commits, committed snapshots, the pull loop, retention, copying a database | package (`Node`) |
| Detecting failed leaders, raising terms, collecting promises, naming a leader, backoff, driving handover and rolling upgrades | external stateless controller |
| Keeping the term record with linearizable reads and compare-and-swap | `TermStore` (etcd, Kubernetes) |
| When to retry, what a client is told, row ids, caches, when to vacuum, schema changes | application |
| Moving bytes between nodes, peer identity, encryption | `Transport`, an interface |

Rules that keep the package generic:

- **It writes no key of its own.** The engine reserves no key space: every byte
  string up to the key limit, the empty one included, is an application's key.
  A package key could collide with one, would appear in iterators, and would be
  removed by a wide `del_range`.
- **It keeps no state outside the data files.** Everything a `Node` keeps in
  memory is safe to lose on restart. `TermStore` holds the cluster's term
  record externally; `Node` never writes sidecar or WAL files on local disk.
- **It calls nothing back.** An application that must react to changes reads a
  version key from `snapshot()`, or reads `changes_since` and checks
  `wait(..., Ack::Majority)` for the snapshot's `Position`.
- **It has no words for tables, rows, statements or isolation levels.** The
  first program built on it is a plain key-value one.

## Why choosing a leader is not enough

Three nodes, A leading. A loses contact with the controller, but C still reaches A:

1. B and C both report position 10. B is chosen.
2. Before C hears of it, C pulls write 11 from A. A counts two of three copies
   and acknowledges 11.
3. B leads from 10 and writes its marker at 11. C and A have forked, and write
   11 is lost.

A lease does not prevent this. A leader can be paused, lose its lease, and go on
after it wakes [6, 7]. The nodes must refuse it. Because a follower's engine
takes no local write of its own and the package keeps no state outside the data
files, a node cannot store its term and vote on disk as Raft does [8, Figure 2].
Instead, the external `TermStore` holds the term record (Vertical Paxos [4]):
a node reads the record before acting on restart, so its term never goes back.

## The words used below

- A **term** is the time of one leader, numbered. The **record** (`TermRecord`)
  says who leads the present term, which markers were registered, who the
  members are, and each member's unique opaque slot number (`node_numbers`).
- The controller **raises** the term to replace the leader. Members **promise**
  the new term: they take nothing from the old leader any more, and report what
  they hold and whether they are healthy.
- The controller **names** a leader that ranks at least as high as a majority.
- The named node writes its **marker** and **registers** it in the record. Only
  then does it lead.
- The **committed position** is how far a majority holds the log (including the
  leader's own marker). Nothing up to there is lost by a failover.
- A leader asks the members to **confirm** the term, to know that it still leads.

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

enum class Ack {
  // Default: leader synced + calling node synced (2 durable copies from a
  // follower, 1 local sync on the leader; no wait for other followers).
  // Immediately visible in calling node's db()->snapshot().
  Caller,
  // Synced on a majority of voting members + leader's marker; survives every
  // failover and visible in node.snapshot().
  Majority,
};

enum class Outcome {
  Committed,   // satisfied the requested Ack level (Caller or Majority)
  Conflict,    // refused on a majority-confirmed leader state
  TooOld,      // refused, plan with base, on a majority-confirmed leader state
  NotApplied,  // nothing was written, and nothing will be
  Unknown,     // applied once or not at all; may carry position if leader gave one
};

struct CommitReply {
  Outcome outcome;
  // Committed: where the write is. Conflict, TooOld: a committed state of the
  // leader that holds what refused the plan. Unknown: optional position if the
  // leader assigned one before stepping down or timing out. Otherwise empty.
  std::optional<Position> at;
  // Committed(Majority) or Conflict/TooOld: node.snapshot() shows `at`.
  // Committed(Caller): node.db()->snapshot() (local durable state) holds `at`,
  // and the node was still in the term whose leader wrote it.
  bool here{false};
};

struct TermRecord {
  std::uint64_t term{0};
  std::string leader;                             // empty: none named yet
  std::map<std::uint64_t, ChangeMarker> markers;  // term -> registered marker,
                                                  // the newest 32 after a Prune
  std::vector<std::string> members;
  std::vector<std::string> previous;              // members before last change
  // Monotonic opaque member slot allocator (1..32,767), usable by higher layers
  // (e.g. for disjoint ID namespaces). Entries are never removed or reused.
  std::uint16_t next_node_number{1};
  std::map<std::string, std::uint16_t> node_numbers;  // member id -> permanent slot
};

class TermStore {
public:
  virtual ~TermStore() = default;
  struct Entry { TermRecord record; std::string version; };
  // The latest record. Reads and swaps are linearizable: a read includes every
  // swap that has returned Yes, and all that an earlier read has shown. Empty if
  // the store cannot say. No record: term 0, empty version.
  virtual auto read(std::chrono::milliseconds timeout) -> std::optional<Entry> = 0;
  // Stores `next` if the record is still at `version`, or if there is none and
  // `version` is empty. A version never comes back, also if an earlier record
  // does. Unknown: it may have stored it, or may still do so.
  enum class Swapped { Yes, No, Unknown };
  virtual auto swap(const std::string& version, const TermRecord& next,
                    std::chrono::milliseconds timeout) -> Swapped = 0;
};

struct NodeOptions {
  std::string id;
  std::size_t max_plan_bytes{std::size_t{64} << 20};  // at most 256 MiB
  // Bounds uncommitted writes in flight above max(committed, leader_marker_seq)
  // on the leader by both count and total encoded bytes, capping pinned snapshots
  // and file IDs during partitions or slow followers without stalling right after
  // promotion while committed == 0 (excluding the promotion marker itself).
  std::size_t max_uncommitted_writes{1024};
  std::size_t max_uncommitted_bytes{std::size_t{64} << 20};
  // Maximum completed outcomes cached per peer session on the leader (>= 1;
  // should exceed peak concurrent commits per peer node).
  std::size_t max_session_outcomes{4096};
  // Maximum concurrently parked OPEN, COMMIT, SETTLE and CATCH_UP requests before
  // immediate refusal.
  std::size_t max_pending_handles{4096};
  // Lease timeout for an active follower copy's FileManifest on the leader; if a
  // copying follower crashes, the lease expires and releases the pinned Snapshot
  // so old data files can be unlinked.
  std::chrono::milliseconds copy_lease_timeout{std::chrono::seconds{60}};
  std::size_t max_concurrent_copies{4};
  // How often a leader refreshes the record and answers idle waiting pulls.
  std::chrono::milliseconds poll_interval{std::chrono::milliseconds{2500}};
  bytecask::Options engine{};  // initial_mode is set by the Node
};

// Refused: this node is outside `members` (until added).
// Copying: the node has no data yet or is copying from the leader.
enum class NodeState { Leading, Following, NoLeader, Refused, Copying, Degraded };

enum class StoreStatus { Ok, Away, Missing, Behind };

struct PeerStatus {
  std::string id;
  std::uint64_t reported_sequence{0};
  std::chrono::milliseconds last_round_trip_age{0};
};

// Typed status snapshot for operators, the controller, and /health.
struct NodeStatus {
  NodeState state{NodeState::NoLeader};
  StoreStatus store_status{StoreStatus::Ok};
  std::uint64_t term{0};
  std::string leader;
  bool leader_registered{false};
  std::vector<std::string> members;
  std::vector<std::string> previous;
  std::string adding_member;   // leader only: member currently being added
  std::optional<Position> committed;  // empty while nothing to show yet
  bool can_write{false};
  std::uint64_t uncommitted_writes{0};
  std::uint64_t lag_sequences{0};
  std::chrono::milliseconds record_age{0};
  std::vector<PeerStatus> peers;  // leader only
};

enum class Changed {
  Done,        // made (or already present/absent — idempotent)
  NotYet,      // not Done when the timeout came; this node leads or is named to
  NotLeading,  // this node does not lead; whether it was made is not known here
  Exhausted,   // add_member: new member id would exceed max slot number 32,767
};

// Where a new term record starts to count. Named, so that the two cannot be
// swapped.
struct RecordStart {
  std::uint64_t first_term = 1;
  std::uint16_t first_node_number = 1;
};

class Node {
public:
  // Creates the database of a cluster's first leader and returns. Throws if the
  // directory holds a data file. open() never creates one for a leader.
  static void initialize(std::filesystem::path dir, const NodeOptions&);
  // Creates the initial term record: term `first_term`, this leader, these
  // members, no marker, and sequential slot numbers starting at
  // `first_node_number`. After a lost record (*If the record or a majority of
  // the disks is lost*), `first_term` must be above every term reached, so a
  // node that was not stopped cannot act in a term of the new record, and
  // `first_node_number` at or above the prior `next_node_number`, so new slots
  // never collide with existing row ids. Validates 1 <= members.size() <=
  // 32767, no duplicates, leader in members, first_term >= 1, and
  // first_node_number >= 1 without exceeding 32,767 (throws
  // std::invalid_argument). Idempotent if the existing record already matches;
  // throws if another exists. Throws also if the store gives no answer within
  // `timeout`. A swap that was sent may then still be carried out, so no node may
  // be started before the same call has returned.
  static void make_record(TermStore&, std::string leader,
                          std::vector<std::string> members, RecordStart = {},
                          std::chrono::milliseconds timeout = std::chrono::seconds{30});
  // Recovery with a record that is there, every node and controller stopped:
  // Raise and Name in one swap. Nothing else in the record changes. Throws if
  // there is no record, if `leader` is not one of its members, or if another
  // process changes the record meanwhile. The timeout is as for make_record. Called
  // again, it raises the term again.
  static void recover_record(TermStore&, std::string leader,
                             std::chrono::milliseconds timeout = std::chrono::seconds{30});

  // Opens what the directory holds and returns immediately without waiting for
  // peers. `dir` must be a subdirectory inside its mount point (not a mount
  // root itself) so sibling swap renames stay on one filesystem. Until there is
  // an open database (or while in NodeState::Refused), db() and snapshot() throw.
  // Non-copyable and non-movable while open. ~Node() calls close() (noexcept).
  // Public methods are thread-safe and may be called concurrently.
  [[nodiscard]] static auto open(std::filesystem::path dir, NodeOptions,
                                 std::shared_ptr<Transport>,
                                 std::shared_ptr<TermStore>) -> Node;
  ~Node();
  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;
  // Cancels and completes all parked handle() callbacks, interrupts pending
  // TermStore swap retries, cancels a running vacuum and waits for it, stops
  // background loops, and closes the engine.
  void close();

  // Committed writes only: no failover loses what it shows, and it never goes
  // back. Throws while the node has nothing to show (e.g. after a restart until
  // committed catches up, or while in NodeState::Refused).
  [[nodiscard]] auto snapshot() const -> bytecask::Snapshot;
  // The node's own database in its latest state, which may hold uncommitted
  // writes that a failover can lose. Replaced when the node is copied; the old
  // DB then throws DbClosed. Throws while no DB is open or in NodeState::Refused.
  [[nodiscard]] auto db() const -> std::shared_ptr<const bytecask::DB>;

  // Commits `plan` at the requested Ack level (default Ack::Caller: leader +
  // calling node; Ack::Majority: majority of voting members + leader's marker).
  // Never sent twice. Throws std::invalid_argument, with nothing written, for
  // a plan over max_plan_bytes or the engine's limits.
  [[nodiscard]] auto commit(bytecask::WritePlan, std::chrono::milliseconds timeout,
                            Ack = Ack::Caller) -> CommitReply;

  // Waits until this node holds `p` at the requested visibility level, which
  // has no default: Reached at Ack::Caller does not mean committed.
  // - Ack::Caller: Reached when local db()->durable_sequence() holds
  //   `p` (used by Ack::Caller sessions after here = false or when passing a
  //   Position).
  // - Ack::Majority: Reached when committed node.snapshot() shows `p`
  //   (comparing strictly against committed snapshots, never uncommitted
  //   durable_sequence()).
  // OtherHistory (for BOTH Ack levels): evaluated strictly against committed
  // node.snapshot() (never uncommitted db()->durable_sequence(), so a forked
  // follower never falsely rejects a live commit before rewinding/copying).
  // Once node.snapshot() exists at S_c = node.snapshot().sequence(), `p = {seq, m}`
  // is OtherHistory as soon as m.since_sequence <= min(seq, S_c) and
  // committed_marker_at(min(seq, S_c)) != m. If m.since_sequence > S_c, this
  // node cannot tell, and wait() asks the leader as catch_up() does, so an
  // abandoned position is answered on an idle cluster too. Reached is checked
  // first and ends the wait at any time. Without a node.snapshot() no marker is
  // compared, and S_c counts as 0 for the question to the leader.
  // A stop ends it as the timeout does.
  enum class Wait { Reached, TimedOut, OtherHistory };
  [[nodiscard]] auto wait(const Position& p, std::chrono::milliseconds timeout,
                          Ack, std::stop_token = {}) -> Wait;

  // Asks the leader for its current end of log, confirms the term on a majority,
  // waits until that position is committed and shown here, and ensures this
  // node has learned its non-zero node_number() from TermRecord. Succeeds when
  // `here` is true: this node then shows every write acknowledged anywhere
  // before the call. With `here` false the timeout or a stop came first, and
  // wait(at, timeout, Ack::Majority) completes the call. `at` is empty if no
  // leader could answer.
  struct CaughtUp { std::optional<Position> at; bool here{false}; };
  [[nodiscard]] auto catch_up(std::chrono::milliseconds timeout,
                              std::stop_token = {}) -> CaughtUp;

  // Leader-only membership changes, called by the controller or operator.
  // Idempotent if the node is already present (add) or absent (remove), and
  // safe to repeat after timeout or restart.
  [[nodiscard]] auto add_member(std::string_view node,
                                std::chrono::milliseconds timeout) -> Changed;
  [[nodiscard]] auto remove_member(std::string_view node,
                                   std::chrono::milliseconds timeout) -> Changed;

  // DB::vacuum, with retain_after lowered to what the members need.
  [[nodiscard]] auto vacuum(bytecask::VacuumOptions = {}) -> bool;
  // Triggers an immediate DB::resume() attempt (the node also calls resume()
  // automatically; a leader steps down before resuming).
  void resume();

  // Asynchronous RPC handler for requests from peers or the controller.
  // `from` is the authenticated peer identity provided by the Transport (never
  // trusted from inside `request`). `Node` copies/parses `request` before
  // `handle()` returns, so `BytesView` need not outlive the call.
  // Never blocks the transport thread: long-lived RPCs (PULL, COMMIT, OPEN,
  // SETTLE, DRAIN_FOR_HANDOVER) park `reply` (bounded by max_pending_handles,
  // which counts OPEN, COMMIT, SETTLE and CATCH_UP alone: parked commits must not
  // keep out what completes them, or what chooses the next leader).
  // `reply` is invoked exactly once (from an internal Node thread, with an
  // error/empty response on `deadline`, `stop`, or `Node::close()`) and must be
  // thread-safe and non-blocking.
  void handle(std::string_view from, BytesView request,
              std::chrono::steady_clock::time_point deadline,
              std::stop_token stop,
              std::function<void(Bytes)> reply);

  // This member's permanent opaque slot number (1..32,767) from TermRecord,
  // or 0 if not yet learned / not a member.
  [[nodiscard]] auto node_number() const -> std::uint16_t;
  [[nodiscard]] auto state() const -> NodeState;
  [[nodiscard]] auto status() const -> NodeStatus;
  [[nodiscard]] auto stats() const -> std::map<std::string, std::int64_t>;
};

// Gives `handle` the requests of this cluster's nodes and controller, with
// authenticated peer identities, and of nobody else.
class Transport {
public:
  virtual ~Transport() = default;
  enum class Sent { Answered, NotSent, Lost };  // Lost: it may have arrived
  struct Answer { Sent sent; Bytes reply; };
  // Delivers a request at most once, and returns the reply to that very request.
  virtual auto call(std::string_view node, BytesView request,
                    std::chrono::milliseconds timeout) -> Answer = 0;
  // Optional async fan-out (default falls back to call() on a helper thread) so
  // CONFIRM and PROMISE fan-out to peers without blocking threads.
  virtual void call_async(std::string_view node, BytesView request,
                          std::chrono::milliseconds timeout,
                          std::function<void(Answer)> done);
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

**`status()` and `stats()`** expose cluster observability to operators, the
controller, and `/health`. `status()` returns the typed `NodeStatus` struct
(term, leader and registration state, `members`, `previous`, `adding_member`,
committed position, engine health/writability, lag, record age, store status
`Ok`/`Away`/`Missing`/`Behind`, and per-peer reported positions and round-trip
ages on the leader). `stats()` returns numeric counters and gauges (commits,
refusals, `TooOld` counts, uncommitted writes/bytes in flight, evicted session
outcomes, parked handle count, and copies served).

**`NodeOptions` validation:** `Node::open()` validates `max_session_outcomes >= 1`,
`max_uncommitted_writes >= 1`, `max_plan_bytes <= 256 MiB`,
`max_uncommitted_bytes >= max_plan_bytes`,
`max_pending_handles >= 1`, and `engine.fail_recovery_on_crc_errors == true`
(throwing `std::invalid_argument` otherwise). With that last option off, the
engine skips a data file it cannot read and opens without its keys. The node
would report a position without all the entries below it, or, if the file was the
newest, a position below what it has acknowledged. It could then be counted for
commits or named leader without them. With the option on, `Node::open()` throws
on such a directory. The operator moves it away, and the node copies as after
a lost disk. With either setting the engine cuts a damaged tail of the newest
file: that a synced entry stays on its disk is an assumption.

## The term record

A **term** is a number that only grows. Each has at most one leader, and that
leader has at most one registered change marker.

Once the record is made, only five changes are made to it while the cluster
runs, each by compare-and-swap on the version just read. (With everything
stopped, the operator's `recover_record` makes Raise and Name in one swap.)

| Change | Caller | Allowed when | Effect |
|---|---|---|---|
| **Raise** | controller | always | `term + 1`, empty `leader` |
| **Name** | controller | `term` has no `leader` | sets `leader` |
| **Register** | named `Node` | caller is `leader`, `term` has no marker | inserts `markers[term]` |
| **Change** | leading `Node` | caller is `leader`, `markers[term]` is registered | adds one member (assigning `next_node_number++` in `node_numbers` if new, up to `32,767`, or keeping its existing slot if previously removed), or removes one that is not the leader (**retaining** the retired id's entry in `node_numbers` forever); old `members` becomes `previous` |
| **Prune** | leading `Node` | caller is `leader`, `markers[term]` is committed on a majority of `members` | removes all but the newest 32 entries from `markers` |

**Why pruning `markers` is safe.** Once the leader of term `T` knows that its
own registered marker `M_T` is held by a majority of `members`, every future
quorum of `members` (and of any subsequent member list reached one change at a
time) intersects that majority at a node whose log holds `M_T`, so that node's
rank is at least `(T, M_T.since_sequence)`. Any log whose newest registered
marker had term `< T` ranks strictly below that, whether its marker is still
listed or not. So any number of the markers below `T` may go, and `T`'s own may
not.

**Why 32 are kept.** Elections need only the newest. When a majority of the
disks is lost there is no quorum that holds it, and the logs that are left may
have older markers only. Without those in the record an abandoned tail of an
early term ranks the same as a log with later commits. 32 terms of history are
a few kilobytes, far below the 1.5 MiB object limit of etcd and Kubernetes.

The leader runs `Prune` once after `markers[term]` becomes committed on a
majority, if the record holds more than 32 (and on `Swapped::No`, re-reads
`TermRecord` and retries if still leading and there are still more; `Change`
and `Prune` serialize naturally via CAS on `version`).

**After `Swapped::Unknown` the caller sends the same swap again until the
answer is `Yes` or `No`** (interrupted if `Node::close()` is called). One of
them has settled it then, and a late copy does nothing. Then it reads the
record, where each change is recognised by its result.

The members of a term cannot change from the moment it is raised until its
leader has registered. **Registering must be a compare-and-swap too:**
otherwise a leader whose term has been raised could still register, and a later
election would trust a history that nobody followed.

A store must give linearizable reads and conditional writes. etcd has both
(linearizable reads by default, revision-comparing transactions [9]). So does
the Kubernetes API via `resourceVersion` [10].

If the store is away, a leader that already leads goes on serving commits and
reads, and no new leader can be elected. A node that starts while the store is
away answers nobody. **No record, or one with a lower term than the node has
met, is taken as a store that is away.** The leader keeps the list it has. *If
the record or a majority of the disks is lost* is the way out.

**A leader reads the record every `poll_interval`**, when it registers its
marker, and before and after each membership change. It adopts the list it
finds. If the term is higher, it steps down, and its answers tell the others.
**It has one call to the record at a time, and uses the answer before making
the next.** The answer of a call that timed out or was abandoned is never used,
or an old answer could move the leader back by more than one member list.

## What a node keeps in memory

Nothing here is stored on local disk. After a restart it is gone, and that is
safe.

- **`term`**, the highest it has met. It never goes down, not even over a
  restart, because **a node reads the record before it sends or answers
  anything**.
- **The leader of that term**, once named. A node that knows none reads the
  record again until it finds one, or a higher term. This is also how a node
  learns that it has been named.
- **Its role**: following, promoting, or leading.
- **On the leader**: the member list, each member's reported position in this
  term, how far the log is committed, uncommitted writes in flight, per-session
  outcome caches, and the node being added (if any).
- **What it shows** to readers (*What a read shows*).

A node **has data** when its directory holds a complete database. One without
data promises nothing, confirms nothing, and cannot be named.

**Every request and reply carries the sender's term**, but for the answer to a
request that the receiver could not read. A receiver in a higher
term refuses it and says so. A node that meets a higher term reads the record
and adopts it before doing anything else. Nothing of another term is acted on,
with two exceptions: a slice already inside `ingest()` may finish, and a copy
may go on (*A node on an abandoned history*).

**Adopting a term** is one atomic step in the node's state machine. A node that
was leading calls `set_mode(Mode::Follower)`, forgets the reports and sessions,
returns `Unknown` for every write it has not acknowledged (carrying `at` if
already applied locally) and `NotApplied` for a plan that wrote nothing, and
sends no acknowledgement, slice or answer of the old term afterwards. If
`set_mode` throws, the engine is degraded, and a second call steps down. The
node promises only after that.

## Choosing a leader and externalized liveness

**The external controller** owns liveness. It is stateless, runs as an active/
standby pair (e.g. two replicas sharing a Kubernetes `Lease`), probes nodes
directly, watches `TermRecord`, and runs three loops:

1. **Failure detection and election.** When the current leader is unhealthy,
   unreachable, stepped down (e.g. after restarting as leader or hitting a disk
   error), or fails to register within the controller's timeout (using plain
   local exponential backoff and per-node cooldowns in the controller):
   - **Raise the term** in `TermStore` (`term + 1`, empty `leader`). Do not
     raise a term that already has no leader; resume collecting promises for
     it instead.
   - **Ask every member in `TermRecord::members` to `PROMISE(term)`.** A node
     adopts `term` first, and only then reads its position, markers, and local
     health (whether its engine is degraded, a promotion is still running, or
     disk is unhealthy). Because it adopts `term` before reporting, it can no
     longer acknowledge anything to an old leader after reporting what it holds.
   - **Wait for promises from a majority of `TermRecord::members`** for this
     term (only nodes with data count; reports for lower terms are never used).
     Once a majority has promised, wait up to `promise_wait` for the other
     members to promise too. Committed writes do not need this wait;
     `Ack::Caller` commits do (*What an `Ack::Caller` commit survives*).
     `promise_wait` is a setting of the controller, 500 ms by default. The wait
     ends early once every member has promised. A dead leader never does, so an
     unplanned failover normally takes this much longer, also for a cluster that
     uses only `Ack::Majority`. Such a cluster may set it to 0.
   - **Name one node that ranks at least as high as a majority** (*Which log is
     the best*): those that promised and do not rank higher than it (itself
     counted) must form a majority of `members`. Of those, name the one that
     ranks highest. Take the next highest only if that one reports that it
     cannot lead, or repeatedly fails to register (local controller cooldowns).
2. **Graceful handover (`hand_over`).** To switch leadership without losing
   uncommitted writes or forking the old leader:
   - The controller polls the leader's `Node::status()` (`PeerStatus::reported_sequence`)
     until `target` is caught up within a small lag threshold, then records
     `t_send` and sends `DRAIN_FOR_HANDOVER(term, target)` to the leader.
   - The leader verifies `target` is in `TermRecord::members` (refusing
     otherwise, and aborting/refusing if `target` is removed mid-drain),
     immediately refuses new plans with `NotApplied`, waits until every
     in-flight plan is answered, its whole log is committed, and `target` has
     reported the leader's own position, starts its local `drain_ttl` timer,
     and replies `Drained(term, drain_ttl)` (a relative duration, avoiding
     cross-host clock assumptions). Because catch-up wait happens in the
     controller beforehand, `DRAIN_FOR_HANDOVER` holds no two-phase catch-up
     state in `Node` and completes in a single short drain + RTT.
   - The leader stays drained until the term advances or its local `drain_ttl`
     timer expires (so if the controller crashes mid-handover, the leader
     resumes accepting plans instead of staying wedged).
   - Once `Drained(term, drain_ttl)` arrives, the controller checks that
     sufficient margin remains within `drain_ttl` measured from `t_send`
     (otherwise retrying `DRAIN_FOR_HANDOVER` rather than racing a resumed
     leader) and runs `Raise -> PROMISE` (waiting for `target`'s promise)
     `-> Name(target)`.
     Because the old leader's full log is committed and on `target`, nothing is
     lost, no write becomes `Unknown`, and the old leader rejoins as a follower
     without needing a full DB copy.
     If a promise ranks higher than `target`'s, the leader has gone on after its
     drain ran out: the controller then chooses as in an election.
3. **Membership changes and rolling upgrades.** The controller invokes
   `add_member` / `remove_member` on the leader and orchestrates sequential
   restarts (*Running on Kubernetes*).

**Safety does not depend on the controller being singular or bug-free.** Even
if two controllers overlap during a lease blip and race to `Raise` and `Name`,
`TermStore` CAS and `Node`'s term/promise/ranking rules guarantee that no
committed write is ever lost.

Viewstamped Replication changes its leader in this order too: a majority stops
the old view, each says what it holds, and the best of those logs is taken
[11, §4.2]. Here `TermStore` settles the new term and the controller drives it.

### Which log is the best

Sequence alone picks an old leader with a long tail that nobody else has.
Markers alone do not order anything: a marker's id is random. So logs are
compared by the term of their last **registered** marker first, and then by
sequence:

- Take the newest of the node's markers that `TermRecord::markers` holds. Its
  term comes first, and then the sequence up to which the log counts.
- **The log counts up to the next marker after that one, without it**, or to
  its end if there is none. A leader writes its marker before it can register
  it, so a crash between the two leaves an unregistered marker. Ranking such a
  log lowest or highest loses acknowledged commits.
- A log with no registered marker in `TermRecord::markers` ranks below all
  others (`(0, 0)`), and such logs rank the same.
- Logs that rank the same are equally good, and any of them may be named.

No committed write depends on naming the highest: any log that ranks at least
as high as a majority has them all.

This is Raft's comparison of two logs [8, §5.4.1], with a registered marker in
the place of an entry's term.

## Becoming the leader

1. Read the record again: the term is this one, this node is named, and there
   is no marker for this term. The node has data, and its engine is not
   degraded. **Every plan that it took in an earlier term has ended** (and any
   in-flight `ingest()` has finished), or a write that hung could still be made
   after a read has shown that it never was.
2. `set_mode(Mode::Leader)`. The engine appends its marker at
   `durable_sequence() + 1` and syncs it.
3. **Register the marker** via compare-and-swap. Only then does the node lead.
   If the record has moved on, the node steps down. Its marker stays in the log
   and is worth nothing, and the node will usually be copied again.

Until the marker is registered, the node sends no slice, takes no plan, and
answers no question.

**A leader never writes after `resume()`.** The engine starts a new history
then, with a marker that belongs to no term. Any failure of the engine ends its
leadership: it steps down, calls `resume()` as a follower, and reports itself
as stepped down to probes so the controller raises a new term.

**The marker must take the sequence right after the node's position.** A fork
is found by comparing markers at a node's own position. With a sequence left
out before the marker, a node that ends there with a write of its own would
look like one that is only behind. The engine leaves none out today, and
`CONTRACT.md` gains a row guaranteeing a promotion's marker is at
`durable_sequence() + 1`.

## How a plan crosses to the leader

**The engine addition.** `WritePlan` shows only its read sequence today, so
nothing outside the engine can encode one. It gains two `const` accessors: its
writes in order and its guards, as views into the plan, and the marker of its
base. The encoding stays in the package, as it does for slices. The leader
rebuilds the plan through `WritePlan`'s public calls with its own size limits,
so what arrives from the network passes the checks a local plan passes.
`proto/cluster.proto` is the schema of a plan and of every message.

**The leader checks the sizes of its own plans too.** `apply_batch` checks only
the total size: a key or value is checked as the plan is built, against the
limits that plan was given. A plan built with larger ones would commit on the
leader and then be refused by every follower's `ingest`, for good. So
`commit()` checks every key and value against the node's `Options` before
`apply_batch`, and a cluster's limits are never lowered.

**The base becomes a read point away from the leader.** A plan built from a
`Snapshot` is sent as that snapshot's `sequence()` and `marker()`. This is
stricter in two ways:

- a key written and deleted again since, or absent and covered by a range
  delete since, counts as changed;
- a plan that needs deletes the leader no longer remembers is `TooOld`. Every
  insert of a new key needs them.

Both refuse a plan the leader itself would take, never the reverse. On the
leader a plan keeps the `Snapshot` base it was built with.

**Snapshot history verification lives in the engine.** `SnapshotCheck::admit()`
in the engine checks the snapshot's sequence and marker against the head before
checking any guard or write set, returning `PlanRefusal::TooOld` if the snapshot
came from a replaced database or another history (matching
`SequenceCheck::admit()`, landed in #980). No external history check is needed
in `Node::commit`.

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

Every write is synced on the leader (`sync = true`) because `changes_since`
ships only durable entries.

**On the leader:**

`commit()` checks the plan's sizes against the node's `Options`, enforces the
`max_uncommitted_writes` / `max_uncommitted_bytes` caps (counted above
`max(committed, leader_marker_seq)` so writes do not stall right after
promotion while `committed == 0` and the promotion marker itself does not
consume the first write slot, waiting up to the deadline or returning
`NotApplied` when at the cap), and calls `apply_batch` with `sync = true`:

- With `Ack::Caller` (default): return immediately (`here = true`) once the
  leader's own `fdatasync` completes — no wait for followers.
- With `Ack::Majority`: wait until a majority of voting `members` holds the
  write and the leader's own marker.

**On another node:**

1. Encode the plan (including the requested `Ack`) and send it in the node's
   open session.
2. The leader checks sizes and the `max_uncommitted_writes` /
   `max_uncommitted_bytes` caps, then applies it with `sync = true`:
   - Under `Ack::Caller`, the leader replies immediately after its own
     `fdatasync` and streams the slice to the calling follower (without waiting
     for any other follower).
   - Under `Ack::Majority`, the leader waits until a majority holds it and the
     leader's own marker, then replies.
3. The calling node waits until it holds `at`, its sequence and its marker, then
   returns:
   - Under `Ack::Majority`, `node.snapshot()` has to show it.
   - Under `Ack::Caller`, it has to be synced here while the node is still in the
     term whose leader wrote it. If the node has adopted a higher term, the
     answer is `here = false`, even if it holds `at`. The check and the adoption
     of a term exclude each other.

The term matters because a slice may be inside `ingest()` when the node promises
a higher term, and land afterwards. The promise did not report that write, so
the new leader may lack it.

| Outcome | When |
|---|---|
| `Committed` (`Ack::Caller`) | Synced on the leader and (when `here = true`) ingested and synced on the calling node before it adopted a higher term, visible immediately in `db()->snapshot()`. From a follower with `here = true`, that is 2 durable copies; from the leader itself (or when `here = false`), 1 copy. See *What an `Ack::Caller` commit survives*. Any later `Ack::Majority` commit promotes `at` to majority-committed. If the wait on the calling node times out, or the node forked or adopted a higher term, `here = false` — call `wait(at, timeout, Ack::Caller)`, which says whether this node holds it and not whether it survives (or `wait(at, timeout, Ack::Majority)` only if majority durability is desired). |
| `Committed` (`Ack::Majority`) | A majority of voting members holds it and the leader's marker. No failover undoes it. `at` is the write's sequence and marker. `here = true` means `node.snapshot()` shows `at`. If the deadline passes before `node.snapshot()` shows `at`, or if this node detects it has forked (marker mismatch on its local `durable_sequence()`, before waiting on `shows`), `commit()` returns early with `Committed` and `here = false` — the commit is durable on a majority, and a subsequent `wait(at, timeout, Ack::Majority)` waits for local rewind/copy to catch up and show `at` (never returning `OtherHistory` under normal failover). A plan that wrote nothing is answered as `catch_up()` is (confirmed on a majority), and the call does not wait for `here`. |
| `Conflict`, `TooOld` | Under both `Ack::Caller` and `Ack::Majority`, the leader refused the plan on a committed state and confirmed it still led (takes end of log after the check, confirms the term on a majority, waits until that position is committed), and the sending node waits until `node.snapshot()` shows `at`; `here = false` says the wait ran out. Confirming refusals on a majority keeps one refusal contract and prevents a partitioned stale leader from reporting bogus conflicts (or SQL `23505` duplicate keys) based on abandoned uncommitted writes. If confirmation or commit fails before the deadline, the answer is `NotApplied`. |
| `NotApplied` | Nothing was written, and nothing will be: no leader took it, the leader was degraded or at `max_uncommitted_writes` / `max_uncommitted_bytes`, or a refusal could not be confirmed on a majority. Retrying is safe. |
| `Unknown` | The deadline passed, the leader stepped down, `apply_batch` threw (other than `std::invalid_argument`), or the reply was lost and could not be settled. Carries `at` if the leader gave one. |

**An exception on the leader** does not say whether the write reached the file:
`DbDegraded` is thrown both before anything is written and after. A degraded
leader answers `NotApplied` without calling `apply_batch`. Once `apply_batch`
is called, `std::invalid_argument` means nothing was written (`NotApplied`),
and anything else is `Unknown`, even if the engine is healthy again later.

### What an `Ack::Caller` commit survives

| Commit | Survives a failover |
|---|---|
| From a follower that is a member, `here = true`, three or four members | Yes, whichever node may be named, while the member list stays and no disk is lost. The leader and the caller either reported it with their promise or have not promised, and the others are no majority. |
| From a follower that is a member, `here = true`, five or more members | If no leader without the write has been named, and the controller had the promise of a node that held the write when it promised, before it named the new leader, and the highest-ranked node can lead. |
| On the leader, on a node that is still being added, or `here = false` | Only if the controller had such a promise in time, as above. A node that is being added is not asked for one. If no member has pulled the write, that leaves the old leader alone. |

So with five members such a follower's commit survives a crash of the leader alone,
as long as the caller's answer reaches the controller within `promise_wait`. It
can be lost if:

- the caller is down, cut off or slower than that;
- the highest-ranked node cannot lead, and the next one lacks the write;
- the caller was cut off together with the old leader, and `commit()` returned
  after the others had named a new one.

The first row holds while the member list stays as it is. After members are
added or replaced, the two nodes may no longer be enough to block a majority.
Once a later write is committed on a majority, every earlier write in the log
is too, and no failover undoes it.

### Sessions and settling lost replies

When a reply is lost, the sending node asks what became of the request instead
of sending the plan again:

- A node opens a **session** with the leader, named by a random id. Each plan
  carries `(session, request_number)` with strictly increasing request numbers
  within the session. All threads of a node share one session, replacing it
  only when the leader refuses it.
- **A node opens one session at a time.** Other threads wait for the answer,
  and no plan is sent in a session before its `OPEN` is answered. An `OPEN`
  that gets no answer is not sent again: the next one uses a new id.
- **An `OPEN` names the session it replaces**, or none. If the leader has
  another open session for that node, it refuses and returns that session's id,
  and the node opens again naming it. Without this, a late `OPEN` could end the
  active session and turn known outcomes into `Unknown`.
- Opening a session ends the same node's earlier sessions immediately and is
  answered only once their running requests have ended. A session ends when its
  leader steps down.
- After a lost reply, the thread sends `SETTLE(session, request)`. If the
  leader holds the outcome, it returns it. If the request is running, it waits
  and returns when it ends. If the request never arrived (and is at or above
  `min_accepted`), the leader records a `NotApplied` tombstone for that request
  number so a late arrival is refused, and returns `NotApplied`.
- **Bounded leader-side outcome cache (no client window tracking).** For each
  open session, the leader keeps a map of completed/settled outcomes up to
  `NodeOptions::max_session_outcomes` (`>= 1`, sized above peak concurrent
  commits per peer node so delayed replies are not unnecessarily evicted into
  `Unknown` and node-wide `catch_up()`) plus one monotonic watermark
  `min_accepted` (initially 0):
  - When the cache exceeds `max_session_outcomes`, the leader evicts the
    lowest-numbered non-running entry `k` (never evicting a running request)
    and sets `min_accepted = max(min_accepted, k + 1)`.
  - If a running request completes after `min_accepted` has already passed its
    number, its outcome may be dropped immediately (returning `Unknown` to any
    later `SETTLE`) or cached until normal eviction — both are safe.
  - Any arriving plan with `request < min_accepted`, or whose number is already
    running, settled, or answered, is refused (`NotApplied`). Thus a late copy
    can never be applied after `NotApplied` was reported, even after eviction.
  - A `SETTLE` for a request that is still running waits for it, even if its
    number is below `min_accepted`.
  - A `SETTLE` for a non-running request below `min_accepted`, or in an unknown
    or ended session, returns `Unknown`.
- A plan in an unknown or ended session returns `NotApplied` (plans are sent
  once).

### Settling `Unknown` with `wait()` and `catch_up()`

After an `Unknown` carrying `at`, `wait(at, timeout, Ack::Majority)` settles
it: `Reached` means committed, `OtherHistory` means abandoned and never
committed. `Reached` at `Ack::Caller` says only that this node holds the write,
which a failover can still drop. That is why `wait()` has no default level.

After an `Unknown` without `at` — and **after a process restart**, which counts
as an `Unknown` because a commit may have been in flight — **once a `catch_up()`
called after it succeeds, a read on this node is conclusive**: the write is
there, or it never will be. A `catch_up()` that was already running when
`commit()` returned does not count.

How `catch_up()` works:

1. Run in an open session (opening one after restart, which drains any running
   requests from the node's previous process).
2. Settle every request of this node whose `commit()` returned `Unknown` (and
   not commits still running on other threads).
3. On the leader: check that the engine is healthy first, then take the end of
   its log (including its own marker). Not merely its current `committed`
   position: an inherited write may not yet be on a majority, and a read that
   missed it would not be conclusive.
4. The leader asks the members to `CONFIRM(term, nonce)` with a fresh nonce
   and waits for replies from a majority (itself included).
5. The leader waits until that position is committed, and replies.
6. The calling node waits until it **shows** that position.

Steps 4–6 are Raft's leader read barrier [12, §6.4], starting from the end of
the leader's log rather than its commit index.

**Resending is the application's decision.** The package never resends a plan.
An application that needs exactly-once across a dead leader includes an
application idempotency key (`ensure_absent(id)` and `put(id)`) and checks for
it after `catch_up()`.

## When a commit counts, following, and what a read shows

### When a commit counts

**A commit is acknowledged once a majority of `members` holds it (the leader
included), and that majority also holds the leader's own marker.** An entry of
an earlier term is committed only indirectly by what follows the current
leader's marker [8, §5.4.2]. Every later leader therefore has every
acknowledged commit.

### Following in a term

Each node other than the leader runs one pull loop over `Transport`:

- A node reads its term and its durable position (`durable_sequence()` and its
  marker there) together and sends `PULL(term, position, max_bytes,
  last_committed, last_vacuum_bound, echo_token)`. A position read under one
  term is never sent under another.
- **The position, the marker there and the marker list that a node reports are
  of one directory at one moment.** That holds for `PULL`, `PROMISE` and
  `REWIND_INFO`. One function reads all three: under the node's state lock, it
  reads `durable_sequence()` and then `markers()` from the same open `DB`, and
  ignores any marker above that sequence. With a position from before a swap and
  a marker from after it, the leader would count entries that the node no longer
  has. Whether this node holds a position, for `here = true` and for
  `wait(..., Ack::Caller)`, is read by the same function.
- **The state lock.** A rewind and the swap of a copy hold it exclusively.
  Reports, adopting a term, `ingest()`, `resume()`, and promotion hold it
  shared. The lock makes none of these wait for another; a promotion still waits
  for plans and `ingest()` to end (*Becoming the leader*). A rewind or a swap
  does not queue for the lock: if it is taken, it tries again later, so a slow
  `fdatasync` in `ingest()` cannot hold up a `PROMISE` behind a waiting swap. A
  request that needs the lock during a rewind or a swap is parked: `handle()`
  never blocks the transport thread.
- **Giving up a copy and marking it ready exclude each other.** `ingest()`,
  `resume()`, and promotion give up a copy before they do anything else. The
  check that a copy is not given up, its rename to `.copy-ready`, and the
  `fsync` after it are one step for them. Otherwise a copy that was given up
  could get the name afterwards, and a crash would swap it in.
- **Vacuum uses one directory too.** `Node::vacuum()` takes the open `DB`, the
  vacuum bound and the committed snapshot together under the shared lock, and
  releases it before it works. It skips, and returns `false`, while the
  committed snapshot is not of the open `DB`: after a restart, a rewind or a
  swap, until a committed position reaches the new one. The engine would refuse
  such a snapshot, and vacuum without one could break a later rewind.
  Before it takes the exclusive lock, a rewind or a swap cancels every running
  vacuum, waits until it has returned, and lets no new one start until it is
  done itself: `DB::close()` would wait for the vacuum too, but with the lock
  held. A vacuum runs from when it takes the `DB` until it returns. The engine
  polls one flag, so each vacuum gets a flag of its own. The node sets it for a
  rewind or a swap, and when the caller's flag is set, which the node polls
  while the vacuum runs. A vacuum that either one stops returns `false`. So does
  a call made during the rewind or the swap, at once and without waiting.
  Checking for that, taking the `DB` and counting the vacuum as running are one
  step. It stops counting however it ends, also when the engine throws, and
  vacuums are allowed again however the rewind or the swap ends.
- **If a step fails under the exclusive lock** once the old `DB` is closed (also
  by a `DB::close()` that throws), the node releases the lock without an open `DB` and reports `Degraded`. Until a
  restart, which finishes the swap or the rewind, it promises nothing, confirms
  nothing, starts no copy and does not retry `resume()`. A refusal by
  `DB::truncate_after` is no failure: under the same lock the node opens its old
  `DB` again, and then copies. After a failure an operator has to restart the
  process: the node does not recover by itself.
- **The term lock.** The term has a lock of its own, held only to change it or
  to compare it, and always taken after the state lock. A pull reads its
  position first and then, still under the state lock, compares the term. If it
  is no longer the term the pull is for, the position is dropped. The other
  order would let an entry that lands after a promise be reported to the old
  leader, which would acknowledge it. The check for `here = true` goes the same
  way, under one hold of the state lock: first that the node holds `at`, then
  that the term is still the same.
  `PROMISE` adopts the term first and reads the position after.
- The leader checks the sender's term, membership, configuration limits, and
  history first:
  - A node ahead of the leader, or with a different marker at its position, is
    told it has forked and switches to copying (*A node on an abandoned
    history*).
  - A pull below what the same member has already reported in this term is
    refused, and the node copies again.
  - A node whose size limits are lower than the leader's is refused
    (`NodeState::Refused`).
  - A refused pull is never counted as a report for commits or vacuum.
- **Bulk slicing preserves group commit, and unit-boundary snapshots eliminate
  the 5+ node snapshot gap.** When answering an accepted `PULL`:
  - The leader always ships bulk slices `[position.sequence + 1 .. head]` up to
    `max_bytes` via `DB::changes_since(snap, from_sequence, max_bytes)` — both
    below and above `committed`, and during initial catch-up right after a
    promotion when `committed == 0`. Concurrent writes in a leader group commit
    therefore travel in one slice and share one follower `ingest()` `fdatasync`.
  - The reply carries the slice, the leader's `committed` position, the
    leader's vacuum bound, and a fresh unique `reply_token` issued on every
    accepted `PULL` reply (including empty keepalives; reset on step-down).
  - A waiting `PULL` is answered as soon as there are new entries, or
    `committed > last_committed`, or `vacuum_bound > last_vacuum_bound`, or
    after `poll_interval`.
- **Commit-unit boundary snapshots inside a single synced `ingest()`.** Because
  the engine's persistent B+ tree makes snapshot capture `O(modified path)` in
  memory with no extra disk I/O, `ingest()` accepts an optional
  `min_snapshot_seq` and output `std::vector<Snapshot>* boundary_snaps = nullptr`.
  The follower passes `min_snapshot_seq = max(m.committed, leader_marker_seq)`
  (where `leader_marker_seq` is carried in the `PULL` reply, because term `T`
  can never commit any sequence below its own promotion marker), or
  `m.committed` of the same reply if that is above the node's position and below
  the marker: a new leader may know of such a position from the term before.
  Internally
  `ingest()` captures persistent-tree roots at each commit-unit boundary
  `>= min_snapshot_seq` (plus a single end-of-slice snapshot when the slice
  ends below `min_snapshot_seq`, so lagging catch-up slices right after a
  promotion with `m.committed == 0` take 1 snapshot rather than freezing
  hundreds of thousands of intermediate versions), and populates
  `boundary_snaps` **only after** the final `fdatasync` and `store_state()`
  succeed — avoiding any callback re-entrancy inside `WriteBarrier` or exposure
  of unsynced state if `append_entries` or `sync()` throws. If the term changed
  while `ingest()` ran, the ingested entries stay and nothing else in the reply
  is used.
- If the engine fails on a follower, the node calls `resume()` automatically
  (retrying until healthy), takes a snapshot after `resume()`, and continues
  pulling.

### What a read shows

`snapshot()` shows **only committed writes**, never going back:

- `snapshot()` returns the newest snapshot the node has taken at or below the
  committed position. A node takes a snapshot on open, resume, directory swap,
  at every commit-unit boundary above `committed` during `ingest()`, and (on
  the leader) after its marker and after each write. Snapshots strictly below
  the newest `committed` snapshot are dropped immediately as `committed`
  advances.
- Because `ingest()` captures a persistent-tree `Snapshot` at every commit-unit
  boundary above `committed`, a follower that has ingested `committed` always
  holds a snapshot at `committed` even when a single bulk slice delivered
  multiple uncommitted units. In a 5-node cluster where F1 pulls `[w1, w2]` in
  one bulk slice and quorum lands at `w1` (pos 2) when F2 reports `w1`, F1
  already holds a snapshot at pos 2 and immediately shows it (`here = true`,
  `wait()` unblocks) without sacrificing group commit or catch-up throughput.
- Because the leader caps uncommitted writes in flight above
  `max(committed, leader_marker_seq)` at `max_uncommitted_writes` and
  `max_uncommitted_bytes`, both leader and followers retain at most
  `max_uncommitted_writes` uncommitted snapshots above `committed` (after the
  new leader's marker commits), bounding pinned B+ tree versions and file IDs
  (`CONTRACT.md`, *Limits — File ids*) during minority partitions.
- **A committed position is used only if the leader accepted the pull it
  answers**: at once as far as the log went when it was sent, and beyond that only
  after the slice is ingested. Snapshots above the old
  committed position are dropped when the directory is swapped.
- **After a restart a node shows nothing until a committed position reaches
  everything it recovered.** It may have shown part of its recovered log before
  and must not go back; uncommitted entries at the tail may be lost and must
  not be shown.
- `status().committed` and `wait(..., Ack::Majority)` speak of what is
  **shown**; `wait(..., Ack::Caller)` checks `Reached` against local
  `durable_sequence()` and `OtherHistory` strictly against committed
  `node.snapshot()` (as soon as `m.since_sequence <= min(seq, S_c)` and
  `committed_marker_at(min(seq, S_c)) != m`).
- **`wait()` asks the leader when the node cannot tell.** If a position's marker
  starts above what the node shows (`m.since_sequence > S_c`), the marker may
  be one that the node has not received yet, or one that a failover abandoned.
  On an idle cluster nothing more arrives to decide it. At either level
  `wait()` then runs a `catch_up()` begun after the call; calls that wait
  together may share one that began after all of them. If that
  succeeds and the node does not show `p`, the answer is `OtherHistory`. The
  position existed before the question, so a leader confirmed after it either
  has `p` in its log or never will. The answer of a `catch_up()` that was
  already running is not used. With no leader, `wait()` ends by its timeout.
- The position in a `PULL`, `PROMISE`, or report is the node's
  `durable_sequence()` and its marker there, whether shown or not.

### What `snapshot()` and `db()` guarantee

| | Guarantee |
|---|---|
| `snapshot()` | Only committed writes: no failover loses what it shows, and it never goes back. Throws while the node has nothing to show (such as after a restart until committed catches up). |
| `db()` | The node's latest state (`std::shared_ptr<const bytecask::DB>`), which may hold uncommitted writes (`Ack::Caller`) that a failover can lose. Replaced when the node is rewound or copied, or a rewind is refused; the old `DB` then throws `DbClosed`. |

- Use `snapshot()` for majority-committed reads that must never roll back; use
  `db()->snapshot()` for local-session reads that want immediate visibility of
  `Ack::Caller` writes synced here.
- A state read through `db()` can be checked later: its snapshot's `sequence()`
  and `marker()` form a `Position`. Once `wait(pos, timeout, Ack::Majority)`
  returns `Reached`, everything in that snapshot (and every `changes_since`
  entry up to it) is majority-committed. `OtherHistory` means its tail was
  abandoned.
- A plan may be built on either. If `commit(..., Ack::Majority)` returns
  `Committed`, everything it read is majority-committed because the engine
  verified its base is on the same history.
- Snapshots, iterators and values already taken stay readable after `DbClosed`.

## Positions, and reading from more than one node

A `Position` is 24 bytes of plain data. A client can carry one from node to
node, in a cookie or a session, and the node it reaches calls `wait()` (with
`Ack::Caller` for local visibility or `Ack::Majority` for committed visibility)
before reading. `wait()` compares the marker as well as the sequence, and
answers `OtherHistory` where a bare sequence would let the client miss its own
write.

`catch_up()` is the stronger form: the read that follows sees every write
acknowledged on any node before the call. A caller whose timeout expires keeps
the `Position` in `CaughtUp::at` and finishes with
`wait(at, timeout, Ack::Majority)`.

## A node on an abandoned history

A leader that dies under load (or a follower that took `Ack::Caller` writes
that were not elected into the new term — e.g. on 5+ nodes when a majority of
other nodes promises without it, or when it ingested them after it had promised
that term) may hold uncommitted tail entries that the new leader does not have.
When it reconnects, the leader of its current term tells it that it has forked.

### Fast path: offline tail rewind (`DB::truncate_after`)

Instead of streaming a full copy of a large database, a forked node rewinds its
local tail back to the last common sequence `S` shared with a **registered
leader of its current term**:

1. **Find the exact common prefix `(S, marker, can_serve_from_S)` on the
   leader.** When a registered leader of term `T` refuses a `PULL` as forked,
   the follower sends its `markers()` list and `durable_sequence()` on the
   forked retry (`REWIND_INFO(term, durable_sequence, markers)`). The leader
   walks both `markers()` lists together from oldest to newest to the first
   divergence; letting `d = min(leader_first_unshared_seq, follower_first_unshared_seq)`
   (or `∞` if the marker lists are identical), the exact last common sequence is
   `S = min(leader.durable_sequence(), follower.durable_sequence(), d - 1)`
   (matching the symmetric rule in *If the record or a majority of the disks is
   lost*). The leader checks against its own actual minimum retained sequence
   (`max_vacuum_floor` / `changes_since` retention floor, rather than
   `retain_after` which can be `0` before every member has reported in term
   `T`) whether it can still stream slices from `S + 1`, and replies
   `(S, marker_at(S), can_serve_from_S)`. Because the leader's marker `M_T` is
   registered in `TermRecord::markers`, every majority-committed write of every
   term `< T` is at `<= S` (`leader_complete`), so `S >= shows` always holds
   and nothing majority-committed is ever truncated. **A node never truncates
   against an unregistered leader or an older term.**
2. **Serialized offline truncation on the closed `DB`.** If `can_serve_from_S`
   is true and `S >= shows`, and once no vacuum runs (*Following in a term*),
   the node acquires its exclusive state/lifecycle
   lock so the `term == T` re-check, `DB::close()`, `DB::truncate_after()`, and
   `DB::open()` are strictly serialized against `PROMISE`, `Adopt`, `ingest()`,
   and promotion (if the term changed before the lock is acquired, the rewind
   is aborted; no `PROMISE` can observe pre-truncation markers and then have
   those entries truncated away). Under that lock, the node closes its `DB`
   (the old `DB` handle throws `DbClosed`, while snapshots already taken remain
   readable) and calls `DB::truncate_after(dir, S, marker)`:
   - **Preconditions & vacuum-floor safety check:** `DB::truncate_after`
     verifies `S <= durable_sequence()`, `S` is a commit-unit boundary (not
     inside `BulkBegin..BulkEnd`), `marker_at(S) == marker`, and
     `S >= max_vacuum_floor` across all data files (*Vacuum under failover*). If
     vacuum ever compacted past `S`, `DB::truncate_after` refuses (`false`) so
     silent key loss is impossible, and the node falls back to full DB copy
     below.
   - **Crash-safe sequence (by sequence range, never `file_id`):** Because
     compacted files receive new higher `file_id`s, data files are ordered by
     their mutually disjoint `[min_sequence, max_sequence]` intervals (never by
     `file_id`). Delete any data and `.hint` files with `min_sequence > S`
     (highest `min_sequence` first, `fsync(dir)`), delete the `.hint` file of
     the single data file spanning `S` (`min_sequence <= S < max_sequence`,
     `fsync(dir)`), `ftruncate` that data file to the exact byte offset right
     after commit unit `S`, and `fdatasync` it.
   - A crash at any step leaves either a valid prefix of the old forked tail
     (which triggers `truncate_after(S)` again on restart) or the truncated log
     at `S`.
3. **Reopen and pull delta.** Reopen `DB` in `Mode::Follower` (rebuilding only
   the single truncated file's `.hint`), reset the vacuum bound to 0, drop
   uncommitted snapshots above `shows`, and pull slices from `S + 1`.

In every normal unplanned leader crash where vacuum has not compacted past the
fork point, rewinding a 500 GB database takes milliseconds, transfers 0 GB of
historical data, and needs no extra disk space.

### Fallback: full database copy (`NodeState::Copying`)

When offline tail rewind is not applicable — a brand-new node joining via
`add_member`, a lost disk, a node that stayed offline past the leader's
`retain_after`, or when `DB::truncate_after` returns `false` (`S < max_vacuum_floor`)
— the node copies the leader's database automatically (`NodeState::Copying`):

**The old directory is kept until the copy is complete.** Removing it first
leaves two nodes of three, and one more failure stops the cluster. Until the
swap, the node keeps its old directory open, continuing to answer `PROMISE`,
`CONFIRM`, and show what it already showed.

1. **Fetch into `staging` via chunked leased copy RPCs.** The follower calls
   `COPY_BEGIN(term)` on the leader, which opens a bounded copy session (capped
   by `max_concurrent_copies`, with a `copy_lease_timeout` lease) holding a
   `DB::create_manifest()` `FileManifest` and returns a `copy_session_id` and
   file manifest. Because `FileManifest` already holds a `Snapshot` pinning its
   sealed files against unlink, `Node::vacuum()` never needs to pause globally
   and can keep compacting unrelated files. The follower streams each file with
   `COPY_CHUNK(copy_session_id, file_id, offset, max_bytes)` (renewing the
   lease on each chunk) into `<dir>.copy-staging`, syncs each file, `fsync`s
   the staging directory, and sends `COPY_END(copy_session_id)`. If a copying
   follower crashes, its lease expires after `copy_lease_timeout`, releasing
   the `FileManifest` so pinned old files can be unlinked (any late chunk for
   an expired lease is rejected and the follower restarts its copy).
2. **Validity rules for a copy.** The copy comes from the leader of the term
   the node is in when it begins. It is given up for good if the node restarts
   before completion, begins a promotion, or gets an entry via `ingest()` or
   `resume()`. To save time it is also abandoned if another leader registers or
   the copy stalls. A higher term with the same leader does not end it. **A
   node that has no data keeps a completed copy whoever leads by then**: it may
   be the copy a majority needs. **A copy is of one directory:** a leader that
   restarted or swapped its own directory since the copy began aborts serving
   it, so files of two histories are never mixed.
3. **Mark ready.** Once all files are synced in `<dir>.copy-staging`, rename
   `<dir>.copy-staging` to `<dir>.copy-ready` and `fsync` the parent directory.
   Only a complete copy that may still be swapped in ever has the
   `.copy-ready` name. If a copy is given up before the swap begins, rename
   `.copy-ready` back to `.copy-staging` and `fsync` the parent before leading,
   ingesting, or resuming. **If that rename or `fsync(parent)` fails**, the
   node must not proceed to lead, ingest, or resume (it enters `Degraded` /
   steps down, because a crash would otherwise swap the abandoned copy in on
   restart).
4. **POSIX two-step directory swap.** `<dir>` must be a subdirectory inside its
   mount point (never the mount point itself, which would fail `rename()` with
   `EBUSY` or `EXDEV`). POSIX `rename()` cannot overwrite a non-empty directory
   (`ENOTEMPTY`), so swapping `.copy-ready` over `<dir>` uses two synced
   renames. Once no vacuum runs (*Following in a term*), the node holds its
   state lock exclusively from the check that the
   copy has not been given up until the new `DB` is open:
   - Remove any pre-existing `<dir>.copy-old` (e.g. from a prior failed cleanup
     without a restart) and `fsync` the parent directory.
   - Close the live `DB`.
   - Rename `<dir>` to `<dir>.copy-old` (if `<dir>` exists) and `fsync` the
     parent directory.
   - Rename `<dir>.copy-ready` to `<dir>` and `fsync` the parent directory.
   - Open the new `DB` and release the state lock.
   - Remove `<dir>.copy-old` and `fsync` the parent directory.
   On startup (`Node::open`), before opening `<dir>`: if `<dir>.copy-ready`
   exists, remove any leftover `<dir>.copy-old` (syncing parent) if `<dir>`
   still exists, then finish the swap (rename `<dir>` to `<dir>.copy-old` and
   `fsync` parent if `<dir>` exists; rename `<dir>.copy-ready` to `<dir>` and
   `fsync` parent). Then delete any `.copy-staging` or `.copy-old` directory
   and `fsync` the parent. Once `.copy-ready` is durably renamed, a crash at
   any point always completes the swap cleanly on restart; a crash before
   `.copy-ready` exists discards `.copy-staging` and reopens `<dir>`, never
   losing both directories.
5. **Committed visibility after swap.** Before it releases the state lock, the
   node drops the old `DB` (its handle throws `DbClosed`) and resets its vacuum
   bound to 0. It shows nothing newer until a committed position reaches the
   copy. What it showed before stays readable.

This takes twice the disk for the duration of the copy.

A node whose disk was lost, or a new machine under the same id, starts with an
empty directory and copies in the same way, counting once the copy completes.
**The old machine must be stopped for good first**, and never started under the
same id again. **A directory from a backup must never be used**: the node would
report less than it once acknowledged, and nothing would show it.

## Restarting a node

A node always opens in `Mode::Follower`, reads `TermRecord` before sending or
answering anything, and adopts its term. **A leader that registered its marker
never leads again in that term after a restart**, since its next marker would
be a second one; it reports itself as stepped down so the controller raises a
new term.

Nodes that restart recover automatically as long as `TermRecord` is intact and
a majority of members has its data. Otherwise, *If the record or a majority of
the disks is lost* applies.

## Vacuum under failover

A vacuum may drop a dead entry that a slow node has not pulled yet, causing it
to miss a delete silently (`CONTRACT.md`, `changes_since`, *Complete and
exactly once*), or drop an older committed value that was only superseded by an
uncommitted write above `committed` — which would make a subsequent
`DB::truncate_after` lose the key instead of restoring the committed value.
So vacuum runs through `Node::vacuum` on every node with two bounds:

- **`retain_after` (for replication streams):**
  - **On the leader**: the lowest position the other members have reported in
    this term in accepted pulls. A member that has not reported in this term
    counts as 0.
  - **On followers**: the highest vacuum bound any leader has sent since start,
    0 before the first reply and 0 again after a rewind or directory swap.
- **`committed_snap` (for safe tail rewind):** `Node::vacuum` passes its
  current majority-committed `node.snapshot()` (and skips compaction until a
  committed snapshot of the open `DB` exists, after a restart, a rewind or a
  swap). Inside `DB::vacuum`,
  `effective_retain_after` is clamped to
  `min(opts.retain_after, committed_snap.sequence())` so compaction **never**
  drops entries above `committed_snap.sequence()` even when `opts.retain_after`
  temporarily exceeds `committed_snap.sequence()` (such as right after a
  promotion before the new leader's marker commits). Compaction retains every
  record that is **live in `head`** (matched by `(file_id, offset)`), **live in
  `committed_snap`** (matched by **`existing->sequence() == entry.sequence`**,
  **never** `(file_id, offset)`, because a prior compaction moves the record to
  a new `file_id` while the immutable `committed_snap` still points to the old
  `file_id`; `committed_snap`-only Puts are counted in `total_bytes` and not in
  `live_bytes` so the `scan.live_bytes != counted` check stays exact), or has
  `entry.sequence > effective_retain_after` (strict `>`, matching
  `changes_since`), so every record needed to reconstruct any sequence
  `S >= committed_snap.sequence()` is preserved losslessly.
  - **Whole-file drop safety:** when `committed_snap` is supplied with
    `committed_snap.sequence() < head.durable_sequence()`, `DB::vacuum` skips
    the fast-path whole-file drop (`live_bytes == 0` in `head`) and scans the
    file against `committed_snap` so keys still live at `committed_snap` are
    not dropped.
  - **Durable `vacuum_floor` in the V02 `.data` file header (20 bytes, fixed,
    CRC-protected, zero sidecars):** every V02 `.data` file starts with a
    20-byte header (`"BCDF"`, `version = 2`, `vacuum_floor` u64 LE, `crc32c`
    over bytes `0..15`), and entries start at offset 20 (`docs/file_format.md`).
    `DB::vacuum` writes `new_floor = max(old_file.vacuum_floor, decision_seq)`
    (where `decision_seq = committed_snap.sequence()`, or `head_seq` made
    durable when called without `committed_snap`) into the compacted file's
    header. Reading `vacuum_floor` is O(1) on open (`DataFile::vacuum_floor()`),
    adds zero entry types and zero per-file overhead beyond the fixed header,
    and keeps `is_compaction_of` unchanged (`file_size(copy) <= file_size(source)`).
    If a file is dropped whole (`scan.total_bytes == 0` or fast path) and raises
    `max_vacuum_floor` above what remaining sealed files already record,
    `DB::vacuum` first makes `decision_seq` durable and then writes, syncs,
    exclusively renames, dir-syncs, hints, and installs a 20-byte header-only
    floor `.data` file (`vacuum_floor = new_floor`, 0 entries) before unlinking
    the dropped file; after dir-syncing the source unlink, any older header-only
    floor file superseded by a newer floor is removed (so at most one
    header-only floor file exists at rest). `DB::truncate_after(dir, S, marker)`
    refuses any rewind with `S < max_vacuum_floor`, and if a compacted file
    carries `vacuum_floor > 0` with `min_sequence > S`, truncates it to its
    20-byte header rather than unlinking it so `max_vacuum_floor` never decreases.

A majority is not enough for `retain_after`: the left-out member would miss a
delete.

**A node being added counts too**, at 0 until the leader has given it a copy
begun after `add_member`, then at the end of that copy, and then at what it
reports in accepted pulls. A further copy does not raise it.

## Adding and removing members

The member list lives in `TermRecord`. The leader changes it one node at a
time.

**Two lists that differ by one node have no two majorities without a node in
common.** So a commit held by a majority of one list is found by any majority
of the next. Hence the safety rule:

> **The leader changes the list only when a majority of the present one holds
> its own marker and everything up to its committed position.**

**A second condition preserves liveness:** a majority of the *next* list holds
the same, so a change cannot leave a cluster unable to commit or change the
list again [12, §4.1; 13].

Steps of a change (one runs at a time, ending only when its swap is settled):

1. Wait for any previous change. Read the record; if the change is already
   there, proceed to step 4.
2. Wait until both quorum conditions hold on the current and next lists. Under
   write load, once a majority of the next list holds what was committed when
   the call started, the leader briefly pauses new plans (up to
   `poll_interval`) so that majority catches up to the tail.
3. Execute the `Change` CAS on the read version (for `add_member`, reusing the
   id's existing entry in `TermRecord::node_numbers` if it was ever a member
   before, or assigning `next_node_number++` if new; if `next_node_number` is past
   `32,767` and the id is new, refuse before CAS with
   `Changed::Exhausted`; for `remove_member`, keep the removed id's entry in
   `node_numbers` permanently so numbers are never reused). Settle
   `Swapped::Unknown` by retrying the same swap until `Yes` or `No`
   (interrupted by `Node::close()`), then read the record again. A caller
   timeout ends the call, not this settle loop.
4. Answer `Done` when the leader counts on the new list and a majority of that
   list holds its marker and everything up to its committed position.

- **Commits and confirmations are counted on the leader's list only.** A node
  confirms a term if it has data and is in that term, whether or not it knows
  it is a member yet.
- A committed position never goes back. If a majority of a new list has reached
  less, it waits where it is.

### Adding a node

Start the node with an id not in `members` and call `add_member` on the leader
(in either order):

1. The leader notes that the node is being added (one at a time, in memory;
   after a leader change, `add_member` is called again on the new leader).
2. **The node fetches a copy, whatever its directory holds.** Even if the node
   is currently in `NodeState::Refused` (outside `TermRecord::members`), it
   periodically polls both `TermRecord` and the current leader. The leader
   distinguishes `"joiner: copy needed"` (for the node currently being added in
   step 1) from `"not a member / refused"`, so a brand-new or previously
   removed node leaves `Refused` to fetch a copy begun after step 1. The leader
   refuses its pulls until it has served that copy, and refuses any pull below
   the end of that copy. While the node was out, vacuum did not wait for it.
3. It follows like any other node, showing committed writes, while not yet in
   any majority (neither asked for promises nor eligible to be named).
4. Once it is close (a pull arriving after the copy is at or past the leader's
   head at the previous pull), the leader executes the `Change` CAS, adding it
   to `members` and allocating its node number in `TermRecord::node_numbers`.

### Removing a node

Call `remove_member` on the leader (throws `std::invalid_argument` if called
for the leader itself):

- If the node is being added, stop starting any new add swap, settle any open
  swap first, and if it landed as a member, remove it.
- **Only when no swap is open and a subsequent read shows the node is not a
  member** does the leader forget its position and copy state. Forgetting
  earlier could let a late add swap bring in a node past a vacuum.
- In-flight plans from the removed node finish normally, and a `SETTLE` waits for
  them. Its session then ends. New plans return `NotApplied` from the removal on,
  and `SETTLE` returns `Unknown` once the session has ended. Added again, the node
  opens a new session.
- Once refused (with `"not a member / refused"`, not `"joiner: copy needed"`),
  the removed node reads the record, sees it is not in `members`, closes its
  `DB` (`db()` and `snapshot()` throw), and enters `NodeState::Refused`,
  periodically polling both `TermRecord` and the current leader in case it is
  added again.
- **Several gone nodes are removed furthest-behind first.** To replace a
  machine under a new id, add the new one then remove the old one.

## Starting a cluster

1. Call `Node::initialize(dir, options)` on the first leader's empty directory.
   (A leader never opens an empty directory automatically, preventing a lost
   disk from silently starting an empty history.)
2. Call `Node::make_record(store, leader_id, members)` to write term 1 with
   the initial leader, member list, and initial node numbers `1..N`.
3. Start every node with `Node::open(dir, options, transport, store)`. The
   first leader promotes, writes and registers its marker, and followers with
   empty directories copy from it automatically.

For a 1-node development or test cluster, call `initialize`, `make_record` with
a 1-member list (e.g. against an in-memory or file-backed `TermStore`), and
`open`.

## Changing settings and upgrading a running cluster

Nodes are restarted one at a time: **followers first, then graceful handover,
then the old leader last.** A node is ready when `state()` is `Following` or
`Leading` and caught up: a follower once it shows the committed position its
leader sent, a leader once its marker is committed.

- **Key, value, and plan size limits can only grow.** A leader refuses a node
  whose limits are lower than its own, not one whose limits are higher. A plan
  from a higher-limit node exceeding the leader's limits returns `NotApplied`.
  Followers are therefore upgraded before the leader.
- **Nodes of two releases talk to each other.** The messages are a schema,
  `proto/cluster.proto`, and have no version: a node passes over a field that it
  does not know, and rejects a kind of request or a value that it does not know.
  A release that adds one of those has to say how a node learns that the others
  know it. Clusters move one release at a time.

## Running on Kubernetes

With automatic-failover-only and externalized liveness, a Kubernetes deployment
maps directly to a standard operator layout:

- **`TermStore`:** One `ConfigMap` or CustomResource (`ByteCaskCluster`) per
  cluster, using `resourceVersion` for `swap()` (`409 Conflict` ->
  `Swapped::No`) and linearizable quorum reads (omitting `resourceVersion` on
  `GET`).
- **Data nodes (`StatefulSet`, 3 or 5 replicas):** One PVC per pod, mounted at
  a parent directory (e.g. `/var/lib/bytecask`) with `<dir>` as a subdirectory
  (`/var/lib/bytecask/data`) so sibling swap renames never hit `EBUSY`/`EXDEV`;
  a headless `Service` for stable peer DNS names; a `PodDisruptionBudget`
  (`minAvailable: 2` for 3 nodes); and a `/health` endpoint backed by
  `Node::status()`. **Set `podManagementPolicy: Parallel` on the `StatefulSet`
  and `publishNotReadyAddresses: true` on the headless `Service`.** By default
  pods start one at a time, each only once the one before is ready, and DNS
  leaves out pods that are not ready. A first pod needs a second one to commit
  its marker and become ready, so a new or fully stopped cluster would wait
  forever. Client traffic goes through a second `Service` that keeps the
  default. Wire `readinessProbe` to `/health` for client routing, but
  **never wire `livenessProbe` to leader reachability or `NodeState::Following`**
  (doing so would crash-loop healthy minority pods during a network partition);
  keep `livenessProbe` strictly for local process deadlock checks.
- **Controller (`Deployment`, 2 replicas, stateless):** Uses a native
  `coordination.k8s.io/v1` `Lease` for active/standby liveness.
- **Recovery** (*If the record or a majority of the disks is lost*)**:** Scale
  the controller to 0, and keep the server process in each pod from opening its
  node until the operator lets it: with `Parallel` all pods start at once, the
  one that has to be held back too.
- **Zero-fork rolling upgrades:** Even though offline `DB::truncate_after`
  rewinds an unplanned leader fork in milliseconds, killing a leader under
  write load still turns in-flight writes into `Unknown` and risks dropping
  un-replicated `Ack::Caller` writes. With `updateStrategy: { type: OnDelete }`
  on the `StatefulSet`, the controller runs one sequential loop:
  1. **Followers first, one by one:** delete an outdated follower pod ->
     `StatefulSet` recreates it -> wait until `/health` reports `Following` and
     caught up.
  2. **Graceful leader switch:** run `DRAIN_FOR_HANDOVER` + `Raise -> PROMISE
     -> Name` from the old leader to an already-upgraded follower (commits full
     tail, switches cleanly).
  3. **Old leader last:** delete the old leader pod (now a follower on the same
     history) -> wait until it rejoins as `Following`. Zero lost or unknown
     writes, zero forks, zero full-DB copies, and safe for raising
     `max_key_bytes` / `max_value_bytes` / `max_plan_bytes`.

## What the transport must guarantee

- **Only nodes of this cluster (and its controller) reach `handle`.** A peer
  can read and write every key, and its position reports are trusted. Identity
  checking is the transport's part (mTLS, service mesh, or private network).
- **A request arrives at most once, or never.** Refused authentication counts
  as never arrived. Proxies must not silently retry requests.
- **A reply is the answer to that request.** Late replies to earlier requests
  are dropped.
- **It turns an id into an address.** The package knows ids only, so nodes may
  move.

**Symmetric links are not assumed.** Real TCP networks experience asymmetric
packet loss and MTU blackholes (small `PULL` requests arrive while large slice
replies drop). Safety never depends on symmetric links: commit progress
requires a follower's durable position *after* ingesting a slice, and `CONFIRM`
requires a round-trip reply carrying a fresh nonce. For leader-reported health
and observability, the leader issues a fresh unique `reply_token` on every
accepted `PULL` reply (including empty keepalives), resets it on step-down, and
counts a subsequent `PULL` as proving round-trip reachability only when its
`echo_token` strictly equals the **latest** issued `reply_token` for that
follower (or via an explicit `CONFIRM` round-trip).

## Costs per commit

- **Under `Ack::Caller` (default):**
  - **On the leader:** one local `fdatasync`, 0 follower RTTs.
  - **Away from the leader:** one RTT to the leader (`fdatasync`), slice
    returned on the waiting `PULL`, one local `fdatasync` on the calling
    follower (2 durable copies total, regardless of cluster size).
- **Under `Ack::Majority`:**
  - **On disk:** one `fdatasync` on the leader, then one on a majority of
    voting followers (the sending node included if it is in that majority).
    Commits in flight together share both.
  - **On the wire:** the plan goes to the leader. Entries come back in a `PULL`
    that is already waiting, so an idle cluster needs one round trip to commit
    and ship back.
- **On the leader:** a range guard on a read point reads every key of the
  range, where a snapshot skips unchanged subtrees. `handle()` is asynchronous
  and never blocks transport threads on waiting pulls, quorum commits, draining
  opens, or settles.
- **Plan size:** a plan is held whole on both sides. `max_plan_bytes` bounds
  its encoded bytes, the same on every node.

## What the design rests on

- `TermStore` provides linearizable reads and true compare-and-swap. The record
  is never restored from a backup, and is recreated only with every node and
  controller stopped: an older term lets an old leader back in.
- The engine's guarantees in `CONTRACT.md`: the same marker at a sequence means
  the same history up to it; a promotion's marker is durable before the mode
  changes; `ingest` is durable before it is visible; vacuum keeps every marker;
  `WritePlan(snapshot)` returns `PlanRefusal::TooOld` when its snapshot was read
  on another history or past the latest sequence (#980). And the engine
  additions this design requires (each with its own `CONTRACT.md` row in its
  engine PR):
  1. `WritePlan` `const` accessors for its operations, guards, and base marker,
     plus `DB::markers()` (online and offline `DB::markers(dir)`) to read a
     database's change markers;
  2. a promotion's marker takes the sequence right after the node's position
     (`durable_sequence() + 1`);
  3. `ingest()` accepts an optional `min_snapshot_seq` (`max(m.committed,
     leader_marker_seq)`) and output `std::vector<Snapshot>* boundary_snaps`
     populated after final `sync()` and `store_state()` so followers capture
     persistent-tree snapshots per uncommitted commit unit `>= min_snapshot_seq`
     inside one synced `ingest()` (and 1 end-of-slice snapshot for catch-up
     slices below `min_snapshot_seq`);
  4. `DB::vacuum()` accepts an optional `committed_snap` (clamping
     `effective_retain_after = min(retain_after, committed_snap.sequence())`,
     matching `committed_snap` liveness by `sequence`, skipping fast-path
     whole-file drop when `committed_snap < head`, and durably recording
     `vacuum_floor` in the fixed 20-byte V02 `.data` file header of
     compacted/floor files); and
  5. offline `DB::truncate_after(dir, sequence, marker)` rewinds a closed
     database by mutually disjoint `[min_sequence, max_sequence]` file intervals
     to a commit-unit boundary `>= max_vacuum_floor` (refusing if vacuum ever
     compacted past `sequence`).
- A synced entry stays on its disk, or the whole disk is gone.
- No rule for safety uses a clock.

## If the record or a majority of the disks is lost

The cluster stops if no leader can be elected because the record is gone, or no
majority of the members still has its data. Recovery requires the operator:

1. **Stop every node and every controller.** Inspect each node's directory
   offline (reading its `durable_sequence()` and `markers()`, completing any
   pending `.copy-ready` swap first). If the record is intact and a majority
   has data after completing pending swaps, simply start the nodes and
   controller again. Do not if a recovery was begun and not finished: its
   leader's marker may not be committed (step 5), or the node that it held back
   may not be emptied (step 4). **A record that the store brought back from a
   backup counts as gone**: it can rank an abandoned log above one with later
   commits. Delete it while everything is stopped.
2. **Choose a log**, in one of the two ways below.
3. **Name the chosen node in the record**, while every node and controller is
   stopped. **The members stay as they are**: a commit made before and one made
   after it are then counted on the same list, so recovery can begin again at
   any point. Add and remove members when it is done, and the node that step 4
   holds back has been emptied.
   - **If there is a record**, change it with
     `Node::recover_record(store, leader)`, which raises the term by one and
     names the leader. Its markers stay: if recovery has to begin again, they
     still tell the logs apart.
   - **If the record is gone:** Create a fresh record with
     `Node::make_record(store, leader, members, {.first_term = t,
     .first_node_number = n})` naming the chosen node as leader and the member
     list used in step 2. **`first_term` must be above every term that the
     cluster has reached.** If terms were used again, an old leader that was not
     stopped could count the pulls of the new followers, and acknowledge commits
     that the new history lacks. Any node in a higher term would take the record
     for a store that is away, and answer nobody. `first_node_number` must be at
     or above the old `next_node_number`. Data files store neither, so log each
     before the swap that raises it: the controller the term, the leader the
     node number. In doubt, take values well above: a term has 64 bits, and an
     election uses one. Node numbers end at 32,767, and each member of the new
     record and each later one uses one.
4. **Start the chosen leader, then the other members.** A node outside the list
   is not started: `add_member` copies it later, whatever its directory holds
   (vacuum may not have waited for it). A majority of the list has to run, so a
   machine that is gone is replaced by a new one under the same id, with an
   empty directory. Every other member keeps its directory until the node has
   rewound it, or replaced it with a copy from the chosen leader (*A node on an
   abandoned history*). Do not empty a member's directory by hand: it may hold
   the only other copy of a commit. One whose data `Node::open()` cannot read is a
   missing log: move it away, do not delete it, and start the node with an empty one,
   like a new machine.
   - **A node may have to be held back.** With the record gone, step 2 goes by
     two lists. Write down which node this is, also if it is chosen now and
     another one may be chosen later: no record says it. A node that is on only
     one of those two lists, and is not the chosen leader, is not started yet.
     Vacuum may not have waited for it, and with its old log it would miss
     deletes without a sign. Once the chosen leader's marker is committed (step
     5), empty that directory and start the node: it copies. The other members
     of the odd list are a majority without it. If recovery begins again before
     that, its log counts like any other, and it is still held back unless it is
     chosen.
5. **Start the controllers only once the chosen leader's marker is committed.**
   The leader's `Node::status()` shows a committed position at or past its
   marker then. Until a majority holds that marker, the other logs rank below
   it, and a controller could name one that lacks commits. **If that does not
   happen, or you cannot tell, stop every node and choose again at step 2.** A
   leader that restarts after it has registered does not lead again in its
   term, so this can be needed though no disk is lost.

The steps keep commits that were acknowledged with `Ack::Majority`: that is what
*acknowledged* means in this section. One with `Ack::Caller` may be lost.

**If there is a record and some log left has a marker that it holds**, take the
best log of its members by *Which log is the best*. This holds too when the
record is one that step 3 wrote: the chosen leader's new marker ranks highest,
wherever it has reached. If the best one cannot be opened, its log is missing:
choose again without it. If it opens but cannot lead, take the best of the
others if a majority has data without it. If none of those has a marker that the
record holds, they all rank the same: choose in the second way. That way has
conditions of its own, and needs no majority without the best one. The best log has
every commit acknowledged before the term of its newest registered marker,
unless an earlier recovery accepted a loss. Commits may be lost if no majority
has data, or if the log taken is not the best.

**If the record is gone, or holds no marker of any log that is left**, nothing
says how the logs rank. What a majority has in common decides instead:

- Two logs agree up to the end of the shorter one, or up to the first marker
  that only one of them has, without it. For each majority of the member list,
  find how far all its logs agree, and take the majority where that is the
  furthest.
- Choose the longest log of that majority. Any acknowledged commit is on a
  majority, which shares a node with this one. Of equal logs take that of a node
  that would be held back otherwise. If several majorities agree as far, `recover`
  takes the longest log of them all.
- **If a member's log is missing**, this decides only if a majority has data and
  all logs that are left are on one history: take the longest. If they differ,
  the missing log may have been the one that a commit shared with the shorter
  of them, and nothing tells.
- **Which member list to use:** of the list after the last `Done` change and
  the list asked for since (or `previous` if none was asked for), take **the
  one with an odd number of nodes**. A majority of the even list contains a
  majority of the odd one, so every commit is on a majority of the odd list.
  Both lists must be logged by the operator/controller, and a next change is
  requested only after `Done`. If there was never a change, take the one list,
  odd or even. A record that is there has the lists: `members` and `previous`.
  The leader has to be on the list that is written. If the record is there and
  the log chosen is that of a node outside `members`, nothing decides.
- **A log is missing** if the disk is lost, if the directory holds no complete
  database (that of a new machine, say), or if it cannot be opened. It does not
  count as an empty log.
- **If the chosen node opens but cannot lead**, and no member's log is missing,
  take the longest log among the other nodes of that same majority. Its own log
  still counts to find the majority, also with a new marker at its end. If a
  log is missing too, nothing tells: the two may have been the only ones with a
  commit.

### The `recover` command: recovery steps that are checked

Steps 1 to 5 are a command of the package, so that no step rests on memory
alone:

- **`recover inspect <dir>`** runs on each node. It takes the directory's lock,
  so it refuses one that a process has open. It completes a pending
  `.copy-ready` swap and prints the node's position and markers, or that there
  is no complete database. That counts as a missing log.
- **`recover start`** takes those reports, chooses the log, and writes the
  record. If the record is gone it also takes the two member lists above,
  `first_term` and `first_node_number`, and logs the list that it used and the
  node that is on only one of the two. It refuses
  - if a member has neither a report nor `--lost <id>`;
  - if no majority has data, or the rules above do not decide, unless
    `--accept-loss <id>` names the log to take. If only the other of the two
    lists has that node, that list is written;
  - unless `--held-back <id>` or `--held-back none` says which node an earlier
    recovery that was not finished held back, or chose while it was on only one
    list, and did not empty yet. There can be several, each with its own
    `--held-back`, and the command says which to name if it has to be run again. A
    lost one need not wait, since it is started with an empty directory. It is
    still to be named until that is done: its old directory may come back;
  - if the record is gone and a list, `first_term` or `first_node_number` is not
    given. It cannot tell whether the values are high enough;
  - if the members that are not held back are no majority. The chosen leader's
    marker could not be committed then, and nothing would end the recovery.

  If nothing of this applies, the record is intact, and a majority of its members
  reports the marker of its term, it writes no record: the nodes and controllers
  can simply be started, but for a node given with `--held-back` whose own log
  does not hold that marker, which is emptied first.

  Else it says which node to start first, and which to hold back. It waits until
  the chosen leader's marker is committed, and only then says that the
  controllers may be started, and the nodes that were held back, emptied. If it is
  interrupted, or the leader fails, it is run again from `inspect`. A leader that
  cannot be opened is then given as `--lost <id>`, and one that cannot be started
  as leader as `--cannot-lead <id>`: it is not chosen, and its log counts only
  where the rules above say so.

It cannot see a process on a machine that it does not reach, nor a controller
that still runs. Before it writes the record, or says that the nodes can simply
be started, it asks the operator to confirm that both are stopped, and that a
record that is there did not come from a backup.

## What applications in this repository need

**The SQL layer** is the first one after the key-value program. Its commits go
through one function, its catalog is in the engine, and its hidden row-id node
numbers come from `Node::node_number()`. Its changes are in
`bytecaskdb-sql-layer/docs/cluster_design.md`.

**The MariaDB plugin** is future work, with a design of its own. Until then it
must not write from two nodes: it counts hidden row ids in memory without a
per-node range.

**The language bindings.** Python can wrap a `Node`. Node.js needs `commit()`
to return a promise. WASM is out of scope: it has one thread and is built on
the engine's module, not on `bytecask.hpp`. Each must keep the five outcomes
apart.

## How the design was checked

Before any code, the rules in this document and in
`bytecaskdb-sql-layer/docs/cluster_design.md` were written as models in P [3]
and checked. `bytecaskdb-cluster/model-check/README.md` says what each model
covers, which rule each check is about, and how to run them:

- **Proven for any size**, by induction [4, 5]:
  - `proof-outcomes`: with one leader, lost/late messages, restarts, and
    bounded leader-side session outcome eviction (`min_accepted`), every
    `Committed` outcome is applied, `NotApplied`/`Conflict`/`TooOld` never is,
    no plan is applied twice, and a `catch_up()` begun after `Unknown` settles
    it conclusively.
  - `proof-failover`: every later leader has every acknowledged commit, across
    arbitrary concurrent controllers raising terms, membership changes, and
    pruning of any number of old markers `< T` once `M_T` is committed on a
    majority.
- **Checked in every order, for a small cluster** (`outcomes`, `failover`,
  `sql`): majority commits, committed-only snapshots (including 5-node
  slice-boundary snapshots), vacuum retention, directory copies and two-step
  POSIX swaps, handover draining, `wait()` for an abandoned position, what an
  `Ack::Caller` commit survives (three to five nodes), member
  additions/removals, lost-record recovery, SQL connection waits on orphaned
  commits, catalog publication, and row-id seeding.
- **Mutation-tested:** rules are removed one at a time in each model and proof
  (`mutants/`) to verify that the corresponding check or invariant fails.

## How it is tested

The first tests need no network: several nodes (and a controller) in one
process over a simulated `Transport` and `TermStore` that inject delays, drops,
asymmetric links, lost replies, and `Swapped::Unknown`.

- **Isolation.** A program on `bytecask.hpp` runs clients writing on every node
  through `commit()` and reading via `snapshot()`, under failovers, handovers,
  restarts, copies, and membership changes, and `scripts/run_isolation_check.py`
  checks the history with Elle [2] for snapshot isolation (and write skew when
  guarded).
- **Outcomes & bounded session GC.** Under lost replies, leader restarts, small
  `max_session_outcomes`, and small `max_delete_log_bytes`: `NotApplied`,
  `Conflict`, and `TooOld` never appear; `Committed` always does; evicted
  outcomes settle via `catch_up()`; late plans below `min_accepted` are never
  applied.
- **5-node snapshot boundaries & bounded uncommitted writes.** In a 5-node
  cluster where F1 pulls ahead of F2 and quorum lands at F2's position, F1
  immediately shows the commit (`here = true`). Under a minority partition,
  uncommitted writes cap at `max_uncommitted_writes` and pinned snapshots stay
  bounded.
- **Async `handle()` under saturation.** Filling transport threads with
  blocking commits/settles never stalls `PULL`, `PROMISE`, or `CONFIRM`.
- **Marker pruning.** A `Prune` after repeated failovers leaves at most 32
  entries in `TermRecord::markers` while preserving election safety.
- **Recovery.** `recover` refuses an open directory, a member without a report,
  and logs it cannot decide between, and can be interrupted and run again at any
  point. Without `--accept-loss`, no acknowledged commit is lost.
- **Asymmetric links.** Dropping large slice replies while allowing small
  `PULL` requests is detected via un-echoed `reply_token`s.
- **Two-step directory swaps.** Crash injection at every rename step during
  copying recovers cleanly without `ENOTEMPTY` or lost data.
- **No package keys.** Random binary keys, the empty key, and full-range
  deletes; every node matches the model.
- **Members & vacuum.** Scaling 3 -> 5 -> 1 under load with leader crashes;
  removed nodes miss nothing when re-added via copy; vacuum never drops entries
  still needed by a member or joiner.
- **Any `TermStore`** passes a conformance suite: two swaps on one version,
  linearizable read after swap, and `Swapped::Unknown` retry. It is
  `tests/term_store_conformance.h`, which needs the public header alone, so that
  an application can check a store of its own.

## Limits of this design (v1)

- **Voting clusters stay small (3 or 5 nodes).** Scaling reads to dozens or
  hundreds of nodes requires non-voting read replicas (`learners`), planned as
  a non-breaking v2 extension.
- **Un-replicated `Ack::Caller` writes can be lost on failover.** Under the
  default `Ack::Caller`, a write from a follower with `here = true` is durable
  on 2 nodes, and one on the leader (or with `here = false`) on 1 node until a
  follower pulls it. If failover elects a leader that lacks the write, it is
  dropped (*What an `Ack::Caller` commit survives*); callers that require zero
  RPO on any minority failure pass `Ack::Majority`.
- **Full DB copy is still needed** when a disk is lost, a new member is added,
  or a forked node stayed offline past `retain_after` / `max_vacuum_floor` so
  `DB::truncate_after` cannot rewind it.
- **With no majority reachable**, `Ack::Majority` commits and elections wait
  until a majority returns (and `Ack::Caller` commits pause once uncommitted
  writes hit `max_uncommitted_writes` / `max_uncommitted_bytes`). Nothing
  majority-committed is ever lost.

## Order of work

1. **One process, no network.** The engine `WritePlan` accessors, encoding,
   sans-I/O protocol core + shell, `commit()`, `PULL` loop, in-memory
   `TermStore` and controller, key-value test program, and Elle run. Benchmark
   read-point `apply_batch` and `changes_since` + `ingest`.
2. **The network and real `TermStore`.** gRPC `Transport`, directory copy
   with two-step swap, Kubernetes `TermStore` and controller.
3. **The SQL layer.**

## References

1. H. Berenson, P. Bernstein, J. Gray, J. Melton, E. O'Neil, P. O'Neil. [A
   Critique of ANSI SQL Isolation Levels](https://arxiv.org/abs/cs/0701157).
   SIGMOD 1995. Snapshot isolation, and write skew.
2. K. Kingsbury, P. Alvaro. [Elle: Inferring Isolation Anomalies from
   Experimental Observations](https://www.vldb.org/pvldb/vol14/p268-alvaro.pdf).
   PVLDB 14(3), 2021.
3. A. Desai, V. Gupta, E. Jackson, S. Qadeer, S. Rajamani, D. Zufferey. P: Safe
   Asynchronous Event-Driven Programming. PLDI 2013. The language of the
   models, with its [checker, PEx and PVerifier](https://p-org.github.io/P/).
4. L. Lamport, D. Malkhi, L. Zhou. [Vertical Paxos and Primary-Backup
   Replication](https://www.microsoft.com/en-us/research/publication/vertical-paxos-and-primary-backup-replication/).
   MSR-TR-2009-63, 2009. A configuration master outside the replicated group.
5. F. Mora, A. Desai, E. Polgreen, S. Seshia. [Message Chains for Distributed
   System Verification](https://dl.acm.org/doi/10.1145/3622876). OOPSLA 2023.
   PVerifier.
6. M. Kleppmann. [How to do distributed
   locking](https://martin.kleppmann.com/2016/02/08/how-to-do-distributed-locking.html),
   2016. A lease without a number that the resource checks does not stop an old
   holder.
7. Kubernetes. [client-go
   `leaderelection`](https://pkg.go.dev/k8s.io/client-go/tools/leaderelection).
   "This implementation does not guarantee that only one client is acting as a
   leader (a.k.a. fencing)."
8. D. Ongaro, J. Ousterhout. [In Search of an Understandable Consensus
   Algorithm](https://raft.github.io/raft.pdf) (extended version). USENIX ATC
   2014. What a server must store, which log is more up to date, and why an
   entry of an earlier term is not committed by counting copies.
9. etcd. [API
   guarantees](https://etcd.io/docs/v3.6/learning/api_guarantees/) and
   [API](https://etcd.io/docs/v3.6/learning/api/). Linearizable reads, and
   transactions that compare a revision.
10. Kubernetes. [API
    concepts](https://kubernetes.io/docs/reference/using-api/api-concepts/). A
    write with an outdated `resourceVersion` is refused with 409; a read
    without one returns the latest data.
11. B. Liskov, J. Cowling. [Viewstamped Replication
    Revisited](https://dspace.mit.edu/handle/1721.1/71763). MIT-CSAIL-TR-2012-021,
    2012. The view change.
12. D. Ongaro. [Consensus: Bridging Theory and
    Practice](https://github.com/ongardie/dissertation). PhD thesis, Stanford
    University, 2014. §4.1: members added and removed one at a time. §6.4:
    read-only queries after a round of heartbeats to a majority.
13. D. Ongaro. [Bug in single-server membership
    changes](https://groups.google.com/g/raft-dev/c/t4xj6dJTP6E). raft-dev,
    2015. Why a leader must have an entry of its own term committed before it
    changes the list.

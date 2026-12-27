# Automatic Failover

Status: **proposed**. No code yet.

**Being revised.** Checking has found mistakes in *Adding and removing members*,
*Handing over to a chosen node*, *Giving up on a leader* and *If the record is lost*.
The description of the pull request lists them. Do not build from these sections yet.

This design replaces a dead leader of a `bytecaskdb-cluster` without an operator,
and without losing a commit that was acknowledged. It builds on
`bytecaskdb-cluster/docs/cluster_design.md` and changes what that document says
wherever the two differ. It is optional: a cluster opened without a `TermStore`
runs as described there, and its leader is replaced by hand.

It needs one small record outside the cluster that can be changed only by
compare-and-swap, and three nodes or more: with fewer, no node can be lost.

The rules were checked as models before any code: *How the design was checked* in
`cluster_design.md` says how, and what that does not show.

## Why choosing a leader is not enough

Three nodes, A leading. A loses contact with whatever chooses the leader, but C
still reaches A:

1. B and C both report position 10. B is chosen.
2. Before C hears of it, C pulls write 11 from A. A counts two of three copies
   and acknowledges 11.
3. B leads from 10 and writes its marker at 11. C and A have forked, and write
   11 is lost.

A lease does not prevent this. A leader can be paused, lose its lease, and go on
after it wakes [1, 2]. The nodes must refuse it. So the package has the rules
that keep commits, and only the record is outside:

| In the package | Outside |
|---|---|
| Terms on every message; refusing a lower one | Keeping the term record |
| Promises by a majority before a leader is named | Starting and replacing machines |
| Which node may lead | Deciding when to give up on a leader, if the application wants its own rule |
| When a commit is acknowledged, what a read shows | |

The package does not run a consensus protocol among its own nodes. In Raft each
server stores its term and its vote before it answers [3, Figure 2]. A follower
here has nowhere to store them: its engine takes no write of its own, and the
package keeps no state outside the data files. Vertical Paxos also puts what
decides a change outside the group, in a configuration master [4].

## What changes in the `Node` interface

| In `cluster_design.md` | With a `TermStore` |
|---|---|
| `Node::open(dir, options, transport)` | takes a `std::shared_ptr<TermStore>` as well |
| `NodeOptions::leader` | must be empty: the record names the leader |
| `NodeOptions::members` | must be empty: the record has the list, and *Adding and removing members* changes it |
| `snapshot()`: the node's latest state | only what is committed. It throws while nothing is shown |
| `db()`: the node's latest state, one `DB` for the `Node`'s life | also the latest state, which may hold writes that are later lost. After a copy it is another `DB`, and the old one throws `DbClosed` |
| An application that follows changes waits on `durable_sequence()` and calls `changes_since` | what it gets is committed once `wait()` for the position of the snapshot it read from returns `Reached`. A node that was copied may lack dropped entries, so a version key read from `snapshot()` is the safer way |
| `here = true`: this node holds the write | this node shows it |
| `Committed`, with another marker at that sequence here: `Unknown` | `Committed` with `here = false`: this node has forked, not the write |
| `state()` is `Forked`: the `DB` is closed | the node is being copied and still works |
| A node that does not lead answers every request with "not the leader" | it also answers a promise and a confirmation |
| `resume()` | on a leader, steps down first |
| A node outside `members` closes its `DB`, and its `state()` is `Refused` | also, until it is being added |
| | `NodeOptions::leader_timeout`, the same on every node: *Giving up on a leader* |
| | `hand_over`, `add_member` and `remove_member`, below |

```cpp
enum class Changed {
  Done,        // the record says so
  NotLeading,  // this node does not lead, or no longer does. Nothing is known of the change
  NotYet,      // the timeout came first. The leader goes on. Call again to go on
};
// To `node`, or to whichever member is the first to be ready if it is empty.
[[nodiscard]] auto hand_over(std::string_view node, std::chrono::milliseconds timeout)
    -> Changed;
// Copies the database to the node, and makes it a member when it has caught up.
[[nodiscard]] auto add_member(std::string_view node, std::chrono::milliseconds timeout)
    -> Changed;
// Throws std::invalid_argument for the leader itself: hand over first.
[[nodiscard]] auto remove_member(std::string_view node, std::chrono::milliseconds timeout)
    -> Changed;
```

All three are for the leader, and can be called again after any answer: a change
that is already made is `Done`.

## The term record

A **term** is a number that only grows. Each has at most one leader, and that
leader has at most one registered change marker.

```cpp
struct TermRecord {
  std::uint64_t term{0};
  std::string leader;                       // empty: none named yet
  std::map<std::uint64_t, ChangeMarker> markers;  // term -> its leader's marker
  std::vector<std::string> members;
};

class TermStore {
public:
  virtual ~TermStore() = default;
  struct Entry { TermRecord record; std::string version; };
  // The latest record. Reads and swaps are linearizable: a read includes every
  // swap that has returned Yes, and all that an earlier read has shown. Empty if
  // the store cannot say.
  virtual auto read(std::chrono::milliseconds timeout) -> std::optional<Entry> = 0;
  // Stores `next` if the record is still at `version`. Unknown: it may have.
  enum class Swapped { Yes, No, Unknown };
  virtual auto swap(const std::string& version, const TermRecord& next,
                    std::chrono::milliseconds timeout) -> Swapped = 0;
};
```

Only four changes are ever made, each to the record just read:

| Change | Allowed when | Effect |
|---|---|---|
| **Raise** | always | `term + 1`, no leader |
| **Name** | the term has no leader | sets the leader |
| **Register** | the caller is the leader, and the term has no marker | adds the leader's marker for this term |
| **Change** | the caller is the leader, and its marker is registered | adds one member, or removes one that is not the leader |

After `Unknown` the caller reads again: each change can be recognised by its
result. Markers are never removed. There is one per failover. So the members of a
term cannot change from the moment it is raised until its leader has registered.

**Registering must be a compare-and-swap too.** Otherwise a leader whose term has
been raised could still register, and a later election would trust a history that
nobody followed.

A store must give a read of the latest value and a conditional write. etcd has
both: its reads are linearizable by default, and a transaction can compare a
key's revision [5]. So does the Kubernetes API, through `resourceVersion` [6].

If the store is away, a leader that leads goes on, and nothing can be elected. A
node that starts then answers nobody until it can read the record.

## What a node keeps in memory

Nothing here is stored. After a restart it is gone, and that is safe.

- **`term`**, the highest it has met. It never goes down, not even over a restart,
  since a node reads the record before it sends or answers anything.
- **The leader of that term**, once it is named. A node that knows none reads the
  record again until it finds one, or a higher term. This is also how a node
  learns that it has been named.
- **Its role**: following, promoting or leading.
- **On the leader**: the members, the position each has reported in this term, how
  far the log is committed, and the nodes that are being added.
- **What it shows** to readers (*What a read shows*).

A node **has data** when its directory holds a complete database. One without
data promises nothing, confirms nothing, and cannot be named.

**Every request and reply carries the sender's term.** A receiver in a higher
term refuses it and says so. A node that meets a higher term reads the record and
adopts it before it does anything else. Nothing of another term is ever acted on,
with one exception: a slice already inside `ingest()` may finish.

**Adopting a term** is one step, under the node's mutex. A node that was leading
calls `set_mode(Mode::Follower)`, forgets the reports and the sessions, and
returns `Unknown` for every write it has not acknowledged and `NotApplied` for a
plan that wrote nothing. It sends no acknowledgement, slice or answer of the old
term afterwards. If `set_mode` throws, the engine is degraded, and a second call
steps down. The node promises only after that.

## Choosing a leader

Any node may do this, or a separate process, or several at once. A chooser keeps
nothing that matters and may stop between any two steps.

1. **Raise the term**, when the leader has been silent for the timeout or asks for
   it. If the record already has a term with no leader, go on with that one. A
   term whose leader registers no marker within the timeout is raised again. A
   chooser that is a node first asks the others, and raises the term only if a
   majority has not heard from the leader either. Otherwise one node that cannot
   reach the leader would stop all the others again and again.
2. **Ask every member to promise the term.** A node adopts the term first, and
   only then reads its position and its markers. So it can no longer acknowledge
   anything to the old leader after it has said what it holds.
3. **Wait for promises from a majority, all for this term.** The majority is of the
   members in the record of this term, and only they are asked and named. Only
   nodes with data count. Reports made for a lower term are never used.
4. **Name the best of them**, by *Which log is the best*. A node says with its
   promise if it cannot lead now: its engine is degraded, or its last promotion
   failed. If that one ranks best, the chooser leaves its report out and names
   the best of a majority without it. If there is no such majority, it names that
   node. Otherwise a node with a full disk and a long log would be named for ever.

Viewstamped Replication changes its leader in this order too: a majority stops the
old view, each says what it holds, and the best of those logs is taken [7, §4.2].
There the group settles the new view by itself. Here the record does.

### Which log is the best

Sequence alone picks an old leader with a long tail that nobody else has. Markers
alone do not order anything: a marker's id is random. So logs are compared by the
term of their last **registered** marker first, and then by sequence:

- Go through the node's markers from the newest. At the first one that the record
  holds, the rank is its term, and the sequence up to which the log counts.
- **A marker that is not in the record counts for nothing, and neither does any
  entry from it on.** A leader writes its marker before it can register it, so a
  crash between the two leaves one that no term knows. Ranking it lowest or
  highest loses acknowledged commits. So does skipping only the marker, if a
  leader could be named without a compare-and-swap.
- The term is compared first, then the sequence. Any node may win a tie, so the
  chooser can prefer one.

This is Raft's comparison of two logs [3, §5.4.1], with a registered marker in the
place of an entry's term.

### Handing over to a chosen node

An operator or an orchestrator that wants a certain node to lead, or wants to stop
the leader, cannot just name another. It calls `hand_over` on the leader:

1. The leader refuses new plans with `NotApplied`. Those it has taken go on.
2. It waits until its whole log is committed, every commit in it is answered, and
   the chosen node has reported the leader's own position. If that takes longer
   than the timeout, it takes plans again: `NotYet`.
3. It raises the term and chooses as in *Choosing a leader*. The chosen node ranks
   as high as any, and is taken in the tie. If it cannot lead, another is.
4. It returns `Done` when the record has a marker for a term that the chosen node
   leads, and `NotLeading` if another node was taken or the timeout came first.

**Nothing is lost, whoever leads next**, not even a write whose client got no
answer: all that the old leader had was committed before it raised the term.
Without the first half of step 2 this would hold only if the chosen node wins.

### Giving up on a leader

Timeouts decide when to try, never what is safe. They still have to be such that
trying ends. There is one, `leader_timeout`, 10 seconds unless it is set, and a
different one on another node is refused as other differences are.

- **A leader is heard in every answer to a pull.** It answers a waiting pull after a
  quarter of `leader_timeout` at the latest, with nothing in it if there is
  nothing. It does not while a write of its own has been in the engine for longer
  than that: a leader whose disk hangs must be given up too.
- **A node that has heard no leader for `leader_timeout` asks the other members.**
  It raises the term if a majority, itself included, has heard none for as long.
- **A chooser that finds a term without a leader never raises it at once.** It
  goes on with that term, as step 1 says. So several choosers do not work against
  each other: they ask for the same promises, and one names the leader.
- **It raises a term that gets no marker, and waits twice as long each time.** The
  wait is `leader_timeout` for the first term after one that has a marker, twice
  that for the second, and so on to 64 times, counted from when the chooser first
  saw the term. The record shows how many terms there have been without a marker,
  so nothing has to be remembered. With a fixed wait, a leader that needs longer
  than that to be ready would be replaced for ever.

An orchestrator that has its own reason to replace a leader raises the term once,
and leaves the rest to the nodes or does it by the same rules.

## Becoming the leader

1. Read the record again: the term is this one, this node is named, and there is
   no marker. The node has data and is not degraded.
2. `set_mode(Mode::Leader)`. The engine appends its marker and syncs it.
3. **Register the marker.** Only then does the node lead. If the record has moved
   on, the node steps down. Its marker stays in the log and is worth nothing, and
   the node will usually be copied again.

Until the marker is registered the node sends no slice, takes no plan and answers
no question. A node that was named and has registered nothing may start again at
step 1, after a restart too.

**A leader never writes after `resume()`.** The engine starts a new history then,
with a marker that belongs to no term. So after any failure of the engine the
leader steps down, calls `resume()` as a follower, and raises the term.

## Following in a term

The pull loop is that of `cluster_design.md`, with these additions:

- A node reads its term and its position together and sends both. That pull is its
  only acknowledgement. A position read under one term is never sent under
  another.
- The leader's reply carries how far the log is committed, and the bound for
  vacuum. A pull carries the values of both that the node used last, 0 after a
  restart or a swap. What came with a refusal does not count. **A waiting pull is
  answered as soon as the leader has a higher one of either**, and not only when
  there are new entries. Otherwise the last commit before a quiet time would not
  be shown on a follower, and one that restarts then would show nothing until
  somebody writes.
- If the term has changed while `ingest` ran, the entries stay and nothing else in
  the reply is used.

## When a commit counts

**A commit is acknowledged once a majority holds it, the leader included, and that
majority also holds the leader's own marker.** The second part is what makes an
entry of an earlier term safe: it is committed by what comes after it, never by
counting its own copies. Raft has the same rule, for the same reason [3, §5.4.2].

It follows that every later leader has every acknowledged commit. A majority
promised the later term, so one of them had acknowledged the commit first. Its
log ranks at least as high as the commit, and the leader's ranks at least as high
as that.

A leader that has reached no majority for `leader_timeout` refuses new plans with
`NotApplied`. Safety does not need it. It bounds what a failover abandons.

## What a read shows

**Nothing that is not committed**, or a client could act on a write that is later
lost. This is what `snapshot()` promises. The engine's live state holds such
writes, so `db()` does not: it can be used, and *What `snapshot()` and `db()`
guarantee* in `cluster_design.md` says what for.

- `snapshot()` returns the newest snapshot the node has taken at or below the
  committed position. A node takes one when it opens or swaps its database and
  after each slice it ingests, and a leader after its marker and after each write.
  Without the one after the marker, `catch_up()` on a new leader would wait until
  somebody writes.
- **A committed position is used only if the leader accepted the pull it answers**,
  and after the slice is ingested. From a leader that says the node has forked it
  means nothing: that sequence is another write here. Snapshots not shown yet are
  dropped when the directory is swapped.
- **After a restart a node shows nothing until such a position has reached
  everything it recovered.** It may have shown some of it before, and must not go
  back; and some of it may be lost, and must not be shown.
- `position()` and `wait()` speak of what is shown. **The position in a pull, a
  promise or a report is another thing:** the node's `durable_sequence()` and its
  marker there, as in `cluster_design.md`, whether it is shown or not.

## Outcomes of a commit under failover

| Outcome | When |
|---|---|
| `Committed` | A majority holds it. No failover undoes it. |
| `Conflict`, `TooOld` | The leader refused it, on a state that is committed, and it still led then. |
| `NotApplied` | No leader took it. |
| `Unknown` | The deadline passed, the leader stepped down, or the reply was lost. It carries the position if the leader gave one. |

**A refusal shows the client what the leader holds**, and so does the `Committed`
of a plan that wrote nothing. So both are answered as `catch_up()` is: the leader
takes the end of its log after the check, asks the members to confirm the term,
and waits until that position is committed. The confirmation alone is not enough:
the write that refused the plan may be on the leader only, and be lost with it. If
either fails before the deadline, the answer is `NotApplied`: nothing was written.

After an `Unknown` with a position, `wait()` settles it: `Reached` means applied,
and `OtherHistory` means it never will be. Without one, `catch_up()` settles it.
A session ends when its leader steps down.

### `catch_up()`

1. The leader settles the caller's unknown requests, as in `cluster_design.md`.
2. **Then it takes the end of its log**, its own marker included. Not what it knows
   to be committed: a write it inherited may be on no majority yet, and a read
   that missed it would not be conclusive.
3. **Then it asks the members to confirm the term**, with a new number. It needs
   an answer from a majority, itself included. An answer to an earlier question
   does not count: it says nothing about now.
4. It waits until that position is committed, and answers.
5. The node returns once it shows that position.

Steps 3 to 5 are how a Raft leader serves a read without writing to its log
[8, §6.4]. Raft starts from its commit index. Step 2 says why that is not enough
here.

## A node on an abandoned history

A leader that dies under load nearly always has writes that nobody else got. It is
told that it has forked when it comes back, and must be copied.

**The old directory is kept until the copy is complete.** Removing it first, as an
operator does in `cluster_design.md`, leaves two nodes of three, and one more
failure stops the cluster. Until the swap the node keeps its old directory open,
and goes on promising, confirming and showing what it showed. Its log still
ranks by its last registered marker, so it is counted for what it holds.

1. The node fetches the leader's files into a second directory beside its own,
   and syncs them.
2. The copy comes from the leader of the node's current term. It is given up if
   the node restarts before it is complete, is about to lead, or ingests an entry.
   Otherwise it could replace a log that is ahead of it.
3. The node closes its database and swaps the directories by renaming. The copy
   has one name while it is fetched and another once it is complete and synced. At
   the next open, with the store or without it, a directory under the first name
   is deleted, and one under the second is swapped in, before anything else. So
   **only a complete copy that may still be swapped in ever has the second name**.
   A copy that is given up is renamed back to the first before the node leads or
   ingests, and the directory that a swap replaces gets the first name too. Each
   rename is synced in the parent before the node does anything else: before the
   next rename, before it reports, leads or ingests, and before anything is
   removed. Otherwise a crash could bring back an old log, or half of one, in the
   place of a newer one.
4. It shows nothing newer until the committed position has reached the copy. What
   it showed before stays readable.
5. The copy may end below what the node has reported to this leader, and a vacuum
   may have dropped what comes after it. The leader refuses such a pull, as in
   `cluster_design.md`, but the node does not stop: it is copied again.

This takes twice the disk for the length of the copy.

A node whose disk was lost, or a new machine under the same id, starts with no
data and is copied in the same way. It counts from the moment the copy is
complete. **The old machine must be stopped for good first**, and never started
under this id again. Two machines under one id are counted as one member, and the
old one would report less than the new one has acknowledged. **A directory from a
backup must never be used**: the node would report less than it once acknowledged,
and nothing would show it.

## Restarting a node

It opens in `Mode::Follower`, always. It reads the record before it answers or
sends anything. A leader that has registered its marker does not lead again in
that term after a restart, since its next marker would be a second one; the term
is raised.

If a majority of the nodes has lost its disks and no leader is left, the cluster
stops, and only the operator can go on:

1. Stop every node, and every other process that chooses leaders. Open each node
   as in step 1 of *If the record is lost*, one with a lost disk too: a complete
   copy beside its directory counts.
2. If a majority has data then, start the nodes again with the store.
3. If not, take the best of the logs there are by *Which log is the best*, or the
   next best if that one cannot be promoted. Go on at step 4 of *Replacing the
   leader by hand*, and start as in *Starting to use failover* with a new record.
   Commits may be lost here, and not only with their disks: if the chosen log is
   not the best one, or does not hold the newest marker of the record, another one
   may have an acknowledged commit that it lacks. Look at both before a directory
   is removed.

## Vacuum under failover

- **The leader** uses the lowest position the other members have reported in this
  term. One not heard from counts as 0.
- **Another node** uses the highest value any leader has sent it since it started,
  and 0 before the first. It is 0 again after the directory is swapped: a bound
  speaks of one history.

A majority is not enough here. The member left out would miss a delete.

- A node that is being added counts as a member here, from the end of the copy that
  the leader gave it. *Adding and removing members* says how it is made sure that
  no other node is missed.

## Adding and removing members

The list is in the record, so no node can disagree about it. The leader changes it,
one node at a time.

**Two lists that differ by one node have no two majorities without a node in
common.** So a commit that a majority of one list holds is found by a majority of
the other, in *Choosing a leader*. That says nothing of lists that differ by two.
Hence the rule for every change:

> **The leader changes the list only when a majority of the present one holds its own
> marker and everything it has acknowledged.**

What was acknowledged under earlier lists is then on a majority of this one, and the
next list is one node away from it. Raft changes its members one at a time for the
same reason, and needs the leader's own entry committed first as well [9, §4.1; 10].
There the list is an entry of the log, and is in force where that is. Here it is in
the record.

- **The leader takes the list from the record when it registers its marker**, and
  goes on with it until it knows that a change was made. In between it may count
  on a list that is one change behind. That is safe, by the same argument. After
  `No` or `Unknown` it reads the record again and takes the list it finds. If the
  term is higher, it steps down.
- **A change is a compare-and-swap on the record that was read**, so one that
  arrives after another was made does nothing.
- **A commit and a confirmation are counted on the leader's list only.** What a node
  outside it reports counts for neither.
- What was acknowledged stays so. If a new list has reached less, the committed
  position waits where it is.

### Adding a node

The operator starts the node with an id that is not in the list, and calls
`add_member` on the leader. The two can come in any order.

1. The leader notes that the node is being added. This is in memory: after another
   leader takes over, the call has to be made again, and starts again.
2. **The node fetches a copy, whatever its directory holds.** The leader refuses its
   pulls until it has given it a copy in this term, and then any below the end of
   that copy. The node may have been a member before. While it was out, nothing held
   back vacuum for it, and nothing in its directory shows that.
3. It follows like any other node, and shows what is committed. It is in no
   majority: it promises nothing, confirms nothing, and cannot be named. The leader
   counts it for vacuum.
4. When a pull of it is at or past the end that the leader's log had at its pull
   before, the leader makes the change.

A majority of four nodes is three. So the node is added when it has its data and not
before: with one of the three others away, commits would stop until the copy is
complete.

### Removing a node

`remove_member` on the leader makes the change. The node may be running or gone. A
leader does not remove itself: it hands over first. From then on the leader refuses
the node, and vacuum does not wait for it. The node reads the record when it is
refused, sees that it is not a member, and closes its `DB`. Until it hears of it, it
goes on showing what it showed.

- **To replace a machine under another id**, remove the old one and add the new one.
  Under the same id no change is needed (*A node on an abandoned history*).
- **A removed id can be used again**, by *Adding a node*, which begins with a
  copy. The old process is stopped for good first, as for any id.
- **Nodes that are gone can be removed one after another**, even when no majority is
  left, as long as the leader still leads and what they had reported covers all it
  has acknowledged. If it does not, that commit may be on their disks alone.

## Starting to use failover

Failover is turned on in a cluster that already runs as `cluster_design.md`
describes, a new one included.

1. Stop the application's writes, and wait until every member has reached the
   leader's `position()`. A member that cannot starts again from an empty
   directory. Remove what is beside the directory under the two names of a copy
   too, or the next open swaps it in. A majority must have reached it before step
   2.
2. Stop every node.
3. Make the record: term 1, the present leader's name, the members, no marker.
4. Start the nodes with the store, and with `leader` and `members` empty.

Step 1 is needed for two reasons. No marker from before is registered, so until
the first leader's is on a majority the other logs all rank the same, and any of
them may win. And a new leader needs promises from a majority with data: with only
one copy made, a leader that restarts could never be replaced.

## What the design rests on

- The store gives the latest record and a true compare-and-swap. The record is
  never restored from a backup or made again: an older term lets an old leader
  back in. *If the record is lost* says how to go on.
- The engine's guarantees in `CONTRACT.md`: the same marker at a sequence means the
  same history up to it; a promotion's marker is durable before the mode changes;
  `ingest` is durable before it is visible; vacuum keeps every marker. And the row
  that `cluster_design.md` adds: a promotion's marker takes the sequence right after
  the node's position.
- A synced entry stays on its disk, or the whole disk is gone.
- No clock. Timeouts decide when to try, never what is safe.

## If the record is lost

Nothing then says which markers were registered. What a majority has in common
does instead:

1. Stop every node, and every other process that chooses leaders. Open each node
   as `cluster_design.md` describes, without the store, as a follower of one that
   is not running, and read its `position()` and its `markers()`.
2. Two logs are the same up to the end of the shorter one, or up to the first
   marker that only one of them has, without it. For each majority of the members,
   find how far all its logs are the same, and take the majority where that is the
   furthest. The members are those of the last record. The list before the last
   change does as well, an older one does not: `stats()` shows the list, and it is
   worth keeping a note of it after each change.
3. Any node of that majority holds every acknowledged commit. An acknowledged commit
   is on a majority, and shares a node with this one. So either this one agrees
   past the commit, or that other majority would agree further. Choose the longest
   log of this majority.

**This needs the data of every member.** If a minority has none, it is still safe
when all the others are on one history: the longest of them holds every
acknowledged commit. If they differ, the operator must choose, and may lose
commits.

Then go on at step 4 of *Replacing the leader by hand* with the chosen node, and
start as in *Starting to use failover* with a new record. If it cannot be
promoted, or cannot be started as leader after that, or the others cannot reach
it, do not go back to step 3 or step 1 there: no list says which of the other logs
is good. Take the longest log among the other nodes of that majority. Empty and
copy one node after another: until a copy is complete, the chosen node's disk may
be the only one with a commit.

## How failover is tested

In one process at first, as in *How it is tested* in `cluster_design.md`, with a
`TermStore` in memory that can be slow, be away, and lose the answer of a swap.
The program with clients on every node runs there while nodes are stopped,
restarted and emptied, leaders are replaced and handed over, and members are added
and removed.

- **Nothing acknowledged is lost, and nothing is shown that is lost later.** Every
  read comes from `snapshot()`, and the history goes to Elle as there.
- **Outcomes**, as there, across a change of leader. After `hand_over` no write that
  the old leader had is missing, whoever leads.
- **Members.** From three nodes to five and back to one, under load, with the leader
  stopped at each step. A node that was removed, missed deletes and is added again
  has the same keys as the others.
- **It goes on.** With a majority up and no more failures, a commit succeeds
  within a bound that follows from `leader_timeout`, also when a promotion takes
  longer than that.
- **Any `TermStore`** passes one set of tests for what this document asks of it: two
  swaps on one version, a read after a swap from another process, a lost answer.

Each rule that `model-check/failover` takes out one at a time is a mutation here.

## Limits of this design

- **An unplanned failover costs the old leader a full copy**, nearly always, if
  there were writes. Cutting its log back to the last common point would avoid it,
  and needs an engine feature that does not exist. A handover does not cost one.
- **A node that is being added starts again** if the leader changes meanwhile.
- **Every commit waits for a majority.** There is no weaker acknowledgement.

## References

1. M. Kleppmann. [How to do distributed locking](https://martin.kleppmann.com/2016/02/08/how-to-do-distributed-locking.html),
   2016. A lease without a number that the resource checks does not stop an old
   holder.
2. Kubernetes. [client-go `leaderelection`](https://pkg.go.dev/k8s.io/client-go/tools/leaderelection).
   "This implementation does not guarantee that only one client is acting as a
   leader (a.k.a. fencing)."
3. D. Ongaro, J. Ousterhout. [In Search of an Understandable Consensus
   Algorithm](https://raft.github.io/raft.pdf) (extended version). USENIX ATC
   2014. What a server must store, which log is more up to date, and why an entry
   of an earlier term is not committed by counting copies.
4. L. Lamport, D. Malkhi, L. Zhou. [Vertical Paxos and Primary-Backup
   Replication](https://www.microsoft.com/en-us/research/publication/vertical-paxos-and-primary-backup-replication/).
   MSR-TR-2009-63, 2009. A configuration master outside the replicated group.
5. etcd. [API guarantees](https://etcd.io/docs/v3.6/learning/api_guarantees/) and
   [API](https://etcd.io/docs/v3.6/learning/api/). Linearizable reads, and
   transactions that compare a revision.
6. Kubernetes. [API concepts](https://kubernetes.io/docs/reference/using-api/api-concepts/).
   A write with an outdated `resourceVersion` is refused with 409; a read without
   one returns the latest data.
7. B. Liskov, J. Cowling. [Viewstamped Replication
   Revisited](https://dspace.mit.edu/handle/1721.1/71763). MIT-CSAIL-TR-2012-021,
   2012. The view change.
8. D. Ongaro. [Consensus: Bridging Theory and
   Practice](https://github.com/ongardie/dissertation). PhD thesis, Stanford
   University, 2014. Read-only queries after a round of heartbeats to a majority.
9. D. Ongaro. [Consensus: Bridging Theory and
   Practice](https://github.com/ongardie/dissertation). PhD thesis, Stanford, 2014.
   §4.1: members added and removed one at a time.
10. D. Ongaro. [Bug in single-server membership
    changes](https://groups.google.com/g/raft-dev/c/t4xj6dJTP6E). raft-dev, 2015. Why a
    leader must have an entry of its own term committed before it changes the list.

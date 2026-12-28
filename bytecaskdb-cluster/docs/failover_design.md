# Automatic Failover

Status: **proposed**. No code yet.

**Being checked.** The text was corrected after the last complete run of the models
and the proof: *Choosing a leader*, *Giving up on a leader*, *A node on an
abandoned history*, and the operator's steps. They have not been run against these
corrections yet.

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

## The words used below

- A **term** is the time of one leader, numbered. The **record** says who leads the
  present one, and who the members are.
- A node **raises** the term to replace the leader. The members **promise** the new
  term: they take nothing from the old leader any more, and say what they hold.
- Whoever collects the promises and **names** the new leader is the **chooser**.
- The named node writes its **marker** and **registers** it in the record. Only then
  does it lead.
- The **committed position** is how far a majority holds the log. Nothing up to
  there is lost by a failover.
- A leader asks the members to **confirm** the term, to know that it still leads.

*Slice*, *session*, *digest* and *forked* are as in `cluster_design.md`.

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
| `state()` is `Forked`: the `DB` is closed | never. It is `Copying` while the leader is known and the node is being copied or has no data yet. It works, and does not count towards a commit |
| A node that does not lead answers every request with "not the leader" | it also answers a promise, a confirmation, and whether it has heard the leader |
| `resume()` | the node calls it by itself, a leader after it has stepped down. A call only makes it try at once |
| Every request carries a digest that has the list of members in it | the list is not in it. The leader goes by the sender's id and its own list |
| A node outside `members` closes its `DB`, and its `state()` is `Refused` | the same, until the leader adds it. It asks again every `leader_timeout` |
| | `NodeOptions::leader_timeout`: *Giving up on a leader* |
| | `Node::make_record`, `hand_over`, `add_member` and `remove_member`, below |

```cpp
// Makes the record: term 1, this leader, these members, no marker. Does nothing if the
// record is this one already, and throws if there is another one. For *Starting to use
// failover*.
static void make_record(TermStore&, std::string leader, std::vector<std::string> members);

enum class Changed {
  Done,        // made
  NotYet,      // not Done when the timeout came. This node leads, or is named to
  NotLeading,  // this node does not lead. Whether it was made is not known here
};
// To `node`, or to any member if it is empty.
[[nodiscard]] auto hand_over(std::string_view node, std::chrono::milliseconds timeout)
    -> Changed;
// Done: it is a member, and a majority with it holds all that is committed.
// After NotYet the leader goes on with it, unless it is still adding another node:
// that ends when it is a member, or with remove_member.
[[nodiscard]] auto add_member(std::string_view node, std::chrono::milliseconds timeout)
    -> Changed;
// Done: it is not a member and is not being added, and a majority without it holds
// all that is committed. After NotYet the leader begins nothing new, but a swap that
// it has sent may still make the change.
[[nodiscard]] auto remove_member(std::string_view node, std::chrono::milliseconds timeout)
    -> Changed;
```

**The last three are for the leader, and are made to be called again.** A program
that lost an answer, or was restarted, calls again and gets the present state: a
change that is there already is `Done`. `Done` rests on a read of the record that
began after the call and shows this node as the leader. Only `Done` says so:
`stats()` on a leader that was replaced and does not know it shows an older list.
The opposite call undoes a change. They throw
`std::invalid_argument` for a call that can never succeed: `hand_over` to a node
that is not a member, and `remove_member` of the leader itself. `hand_over` with
an empty name means that this node is not to lead. It is repeated on the same
node, where `NotLeading` then says that it does not.

**`open()` waits for nobody.** It opens what the directory holds and returns. Until
there is a database `db()` and `snapshot()` throw. `state()` is `NoLeader` until the
node has heard from the leader of its term.

**`stats()` shows an operator** the term, its leader and whether that has
registered, the members, the list before the last change, the committed position,
and how long ago the record was last read. If it cannot be read, it says whether
the store is away, there is no record, or its term is lower than one this node has
met. On the leader it also shows the node being added, and the position and last
request of each.

## The term record

A **term** is a number that only grows. Each has at most one leader, and that
leader has at most one registered change marker.

```cpp
struct TermRecord {
  std::uint64_t term{0};
  std::string leader;                       // empty: none named yet
  std::map<std::uint64_t, ChangeMarker> markers;  // term -> its leader's marker
  std::vector<std::string> members;
  std::vector<std::string> previous;        // the members before the last change
};

class TermStore {
public:
  virtual ~TermStore() = default;
  struct Entry { TermRecord record; std::string version; };
  // The latest record. Reads and swaps are linearizable: a read includes every
  // swap that has returned Yes, and all that an earlier read has shown. Empty if
  // the store cannot say.
  // There is no record: term 0, and an empty version.
  virtual auto read(std::chrono::milliseconds timeout) -> std::optional<Entry> = 0;
  // Stores `next` if the record is still at `version`, or if there is none and
  // `version` is empty. Unknown: it may have.
  enum class Swapped { Yes, No, Unknown };
  virtual auto swap(const std::string& version, const TermRecord& next,
                    std::chrono::milliseconds timeout) -> Swapped = 0;
};
```

Once the record is made, only four changes are made to it, each to the record just
read:

| Change | Allowed when | Effect |
|---|---|---|
| **Raise** | always | `term + 1`, no leader |
| **Name** | the term has no leader | sets the leader |
| **Register** | the caller is the leader, and the term has no marker | adds the leader's marker for this term |
| **Change** | the caller is the leader, and its marker is registered | adds one member, or removes one that is not the leader. The list it replaces becomes `previous` |

**After `Unknown` the caller sends the same swap again until the answer is `Yes` or
`No`.** One of them has settled it then, and a late copy does nothing. Then it reads
the record, where each change can be recognised by its result.

Markers are never removed. The members of a term cannot change from the moment it is
raised until its leader has registered.

**Registering must be a compare-and-swap too.** Otherwise a leader whose term has
been raised could still register, and a later election would trust a history that
nobody followed.

A store must give a read of the latest value and a conditional write. etcd has
both: its reads are linearizable by default, and a transaction can compare a
key's revision [5]. So does the Kubernetes API, through `resourceVersion` [6].

If the store is away, a leader that leads goes on, and nothing can be elected. A
node that starts then answers nobody. **No record, or one with a lower term than
the node has met, is taken as a store that is away.** The leader keeps the list
that it has. *If the record or a majority of the disks is lost* is the way out.

**A leader reads the record every `leader_timeout`**, when it registers its
marker, and before and after each change of the members. It takes the list it
finds. If the term is higher, it steps down, and its answers tell the others. So
whoever raises a term need not reach any node. **It has one call to the record at
a time, and uses the answer before it makes the next.** The answer of a call that
it gave up is not used. Otherwise an old answer could put it back by more than one
list.

## What a node keeps in memory

Nothing here is stored. After a restart it is gone, and that is safe.

- **`term`**, the highest it has met. It never goes down, not even over a restart,
  since **a node reads the record before it sends or answers anything**.
- **The leader of that term**, once it is named. A node that knows none reads the
  record again until it finds one, or a higher term. This is also how a node
  learns that it has been named.
- **Its role**: following, promoting or leading.
- **On the leader**: the members, the position each has reported in this term, how
  far the log is committed, and the node that is being added.
- **What it shows** to readers (*What a read shows*).

A node **has data** when its directory holds a complete database. One without
data promises nothing, confirms nothing, raises no term, and cannot be named.

**Every request and reply carries the sender's term.** A receiver in a higher
term refuses it and says so. A node that meets a higher term reads the record and
adopts it before it does anything else. Nothing of another term is ever acted on,
with two exceptions: a slice already inside `ingest()` may finish, and a copy may go
on, as *A node on an abandoned history* says.

**Adopting a term** is one step, under the node's mutex. A node that was leading
calls `set_mode(Mode::Follower)`, forgets the reports and the sessions, and
returns `Unknown` for every write it has not acknowledged and `NotApplied` for a
plan that wrote nothing. It sends no acknowledgement, slice or answer of the old
term afterwards. If `set_mode` throws, the engine is degraded, and a second call
steps down. The node promises only after that.

## Choosing a leader

Any node may do this, or a separate process, or several at once. A chooser keeps
nothing that matters and may stop between any two steps.

1. **Raise the term**, when the leader is given up. *Giving up on a leader* says
   when. A term that has no leader is not raised: there is nobody to give up, and
   promises are as good later as at once. **Whoever raised it goes on with it at
   once. Any other member does when it has seen it without a leader for
   `leader_timeout`:** the one that raised it may have stopped, or may be waiting
   for the node that it wants.
2. **Ask every member to promise the term.** A node adopts the term first, and
   only then reads its position and its markers. So it can no longer acknowledge
   anything to the old leader after it has said what it holds.
3. **Wait for promises from a majority, all for this term.** The majority is of the
   members in the record of this term, and only they are asked and named. Only
   nodes with data count. Reports made for a lower term are never used.
4. **Name one that ranks at least as high as a majority**, by *Which log is the
   best*: those that promised and do not rank higher than it, itself counted, must
   be a majority of the members. Of the nodes that may be named so, take the best
   that can lead. Among equals a chooser takes itself, since it has just reached a
   majority. If none can lead, ask the members that have not promised: the one
   that raised the term for two `leader_timeout`s, any other for half of one. So
   another member goes on with the term meanwhile, and may reach one that can. If
   there is still none, name one that cannot, each in turn: the term's number
   gives a place in the record's list, and a member that may not be named passes
   its turn to the next.

**A node says with its promise if it cannot lead now:** its engine is degraded, or
its last promotion has not ended, or one of these is true and it has ingested
nothing but markers and completed no copy since:

- its last promotion failed;
- its engine failed while it led;
- no majority pulled from it while it led, counted as in *Giving up on a leader*.

Without this a node with a full disk and a long log would be named for ever: a
marker still fits where a write does not. Two such nodes would take turns if the
other's marker counted. Some of these nodes are well again, so they are named when
there is no other. A restart ends all three as well.

Viewstamped Replication changes its leader in this order too: a majority stops the
old view, each says what it holds, and the best of those logs is taken [7, §4.2].
There the group settles the new view by itself. Here the record does.

### Which log is the best

Sequence alone picks an old leader with a long tail that nobody else has. Markers
alone do not order anything: a marker's id is random. So logs are compared by the
term of their last **registered** marker first, and then by sequence:

- Take the newest of the node's markers that the record holds. Its term comes first,
  and then the sequence up to which the log counts.
- **The log counts up to the next marker after that one, without it**, or to its
  end if there is none. A leader writes its marker before it can register it, so a
  crash between the two leaves one that no term knows. Ranking such a log lowest
  or highest loses acknowledged commits.
- A log with no registered marker ranks below all others, and such logs rank the
  same.
- Logs that rank the same are equally good, and any of them may be named.

This is Raft's comparison of two logs [3, §5.4.1], with a registered marker in the
place of an entry's term.

### Handing over to a chosen node

An operator or an orchestrator that wants a certain node to lead, or wants to stop
the leader, cannot just name another. It calls `hand_over` on the leader:

1. The leader waits until the chosen node is close: a pull that arrived after the
   call is at or past the end that the leader's log had at the pull before.
   Without a name, the first member that is. Plans are taken as usual, so a node
   that is away stops nothing.
2. It refuses new plans with `NotApplied`, and waits until every plan it has taken
   is answered, its whole log is committed, and the chosen node has reported the
   leader's own position.
3. It raises the term and chooses as in *Choosing a leader*. If the chosen node is
   not in the list of the record that it is about to raise, it goes back to step
   1. It says with its own promise that it cannot lead, so it is named only if no
   other can. It waits for the promise of the chosen node too, for half of
   `leader_timeout`. That one ranks as high as any, and is taken if it can lead.
   If the leader knows of no higher term `leader_timeout` after it began to refuse
   plans, it takes them again and goes back to step 1.
4. It answers when the record has the marker of the new leader: `Done` if that is
   the chosen one, `NotLeading` if it is another, `NotYet` if it is this node
   again.

If the timeout comes before the leader knows of a higher term, it takes plans
again and answers `NotYet`. If it comes later, the answer is `NotYet` when the
record names this node, and otherwise `NotLeading`. A node that raised the term in
step 3 and answered `NotLeading` does not lead in that term: if it is named all
the same, it does not promote, and the others raise the term.

On a node that does not lead the call changes nothing. It answers `NotYet` if the
record names this node, and otherwise `NotLeading`.

**Nothing is lost then, whoever leads next**, not even a write whose client got no
answer: all that the old leader had was committed before it raised the term, and
it took nothing after. So it need not be copied either. Only if it has taken plans
again, and the raise arrives after that, is it a failover like any other.

`close()` does not hand over. The commits in flight return `Unknown`, and the others
give the leader up after `leader_timeout`. A program that stops a leader on purpose
hands over first.

### Giving up on a leader

Timeouts decide when to try, never what is safe. They still have to be such that
trying ends. There is one, `leader_timeout`, 10 seconds unless it is set.

**When a node has heard the leader.** An answer to a pull counts, a refusal
included, if the leader of the node's term gave it while it led: registered, and
not stepped down. A part of a copy does not count: a node that is being copied, or
has no data yet, goes on pulling, and is refused.

- The leader answers a waiting pull after a quarter of `leader_timeout` at the
  latest, with nothing in it if there is nothing. The pull carries the setting of
  its node, and the shorter one of the two is used. So one node after another can
  be changed.
- **In two cases it answers no pull:** while a write of its own has been in the
  engine for longer than a quarter of `leader_timeout`, and while it does not
  reach a majority. A leader whose disk hangs, or that most nodes cannot reach,
  must be given up by those that still reach it too.
- **A leader reaches a majority** if so many members, itself counted, have pulled,
  or had a pull waiting, within the last `leader_timeout`: for each the setting
  that its pull carries. A pull that it refused before it had registered counts
  too. A pull does not count, and says so, if its node could not write what it was
  last sent, an entry or a part of a copy, or has been writing it for longer than
  a quarter of `leader_timeout`.
- While the leader does not reach a majority, it refuses new plans with
  `NotApplied`, and says that it has heard no leader if it is asked. **A node that
  could not write is still sent the same again**, marked as no answer of a leader:
  it does not count as having heard one. Otherwise a disk that failed once could
  never show that it is well. All other requests are answered as always, those for
  a copy included.
- **A new leader** answers pulls for `leader_timeout` after it has registered, also
  before a majority has pulled, or its marker would never leave it. It takes no plan
  until a majority has: with links down, and no majority without it, it would else
  have the longest log each time and be named again and again.
- A node gives up a pull that has no answer after half of `leader_timeout`, and
  pulls again a quarter of it after a refusal.
- **A pull, its answer and `ingest()` must take less than a quarter of
  `leader_timeout`** together, for a plan of `max_plan_bytes` as well, and so must
  one `apply_batch` on the leader, with every key that the guards of a plan read. If
  not, a healthy leader is replaced. `leader_timeout` is set to fit.

**When a node raises the term.** A node that has not heard its leader for
`leader_timeout` reads the record, whether it is a member or not. That is also how
one that is being added finds the next leader. It goes on to raise the term only
if it is a member there, has data, and can write: its engine is not degraded, and
has no call that has taken longer than a quarter of `leader_timeout`.

- It counts from the last time it heard the leader, or from when it saw that
  leader's marker in the record, whichever is later. A new leader could answer
  nobody before it had registered, and a node that has just started has heard
  nobody.
- It asks the other members. It raises the term if a majority, itself included,
  has heard nothing for `leader_timeout` either, each by its own setting. One that
  has no data or cannot write says that it cannot tell. Only the answers to the
  last question count. Otherwise one node that cannot reach the leader would stop
  all the others again and again.
- A leader that steps down after a failure of its engine, or that finds after a
  restart that it leads the present term, raises it at once and asks nobody. It
  tries again until the record has a higher term.

**When a term gets no marker.** A leader was named and does not register. The term
is raised again, by whoever sees it first, `leader_timeout` after it first saw who
is named, and **twice as long for each of the twelve terms before it that has no
marker**, up to 64 times. The record shows which they are, so nothing has to be
remembered. With a fixed wait, a leader that needs longer than that to be ready
would be replaced for ever. One that needs longer than the longest wait still is.
Broken nodes that register, and then fail, take some of the twelve terms, and the
longest wait is shorter then. The others may need up to 15 times `leader_timeout`
with one such node of three, and 3 times with two of five.

A named node whose promotion fails does not raise the term. It starts again at
step 1 of *Becoming the leader*, after a restart too, until the others raise it.
Otherwise each failure would double the wait.

An orchestrator that has its own reason to replace a leader need only raise the
term.

## Becoming the leader

1. Read the record again: the term is this one, this node is named, and there is
   no marker. The node has data, and its engine is not degraded. **Every plan that
   it took in an earlier term has ended**, or a write that hung could still be
   made after a read has shown that it never was.
2. `set_mode(Mode::Leader)`. The engine appends its marker and syncs it.
3. **Register the marker.** Only then does the node lead. If the record has moved
   on, the node steps down. Its marker stays in the log and is worth nothing, and
   the node will usually be copied again.

Until the marker is registered the node sends no slice, takes no plan and answers
no question.

**A leader never writes after `resume()`.** The engine starts a new history then,
with a marker that belongs to no term. So any failure of the engine ends its
leadership (*Giving up on a leader*), and it calls `resume()` as a follower.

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
- If the engine fails, the node calls `resume()` by itself, again until it works,
  and goes on pulling. No operator is needed for a disk that was full or slow for
  a time.

## When a commit counts

**A commit is acknowledged once a majority holds it, the leader included, and that
majority also holds the leader's own marker.** The second part is what makes an
entry of an earlier term safe: it is committed by what comes after it, never by
counting its own copies. Raft has the same rule, for the same reason [3, §5.4.2].

It follows that every later leader has every acknowledged commit. A majority
promised the later term, so one of them had acknowledged the commit first. Its
log ranks at least as high as the commit, and the leader's ranks at least as high
as that.

## What a read shows

**Nothing that is not committed**, or a client could act on a write that is later
lost. This is what `snapshot()` promises. The engine's live state holds such
writes, so `db()` does not: it can be used, and *What `snapshot()` and `db()`
guarantee* in `cluster_design.md` says what for.

- `snapshot()` returns the newest snapshot the node has taken at or below the
  committed position. A node takes one when it opens, resumes or swaps its
  database and after each slice it ingests, and a leader after its marker and
  after each write. Without the one after the marker, `catch_up()` on a new leader
  would wait until somebody writes.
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
| `NotApplied` | Nothing was written, and nothing will be: no leader took it, or one refused it and could not show that it still led. |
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
2. The copy comes from the leader of the term the node is in when it begins. It is
   given up for good if the node restarts before it is complete, begins a
   promotion, or gets an entry, by `ingest()` or because `resume()` finds one.
   Otherwise it could replace a log that is ahead of it. To save time it is also
   given up when another leader has registered, or when the leader of the node's
   term has and sends no part for `leader_timeout`. It begins again from the leader
   of its term. A higher term with the same leader does not end it. **A node that
   has no data keeps a copy that is complete, whoever leads by then:** it may be the
   one that a majority needs. **A copy is of
   one directory:** a leader that has restarted, or replaced its own directory,
   since the copy began does not go on with it. Files of two histories would make
   a log that no check finds wrong.
3. The node closes its database and swaps the directories by renaming. The copy
   has one name while it is fetched and another once it is complete and synced. At
   the next open, with the store or without it, a directory under the first name
   is deleted, and one under the second is swapped in, before anything else. So
   **only a complete copy that may still be swapped in ever has the second name**.
   A copy that is given up is renamed back to the first before the node leads,
   ingests or resumes, and the directory that a swap replaces gets the first name
   too. Each
   rename is synced in the parent before the node does anything else: before the
   next rename, before it reports, leads or ingests, and before anything is
   removed. Otherwise a crash could bring back an old log, or half of one, in the
   place of a newer one.
4. It shows nothing newer until the committed position has reached the copy. What
   it showed before stays readable.
5. The leader refuses a pull below what the node has reported to it, as in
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

It opens in `Mode::Follower`, always. **A leader that has registered its marker
does not lead again in that term after a restart**, since its next marker would be
a second one. It raises the term.

Nodes that restart go on by themselves as long as the record is there and a
majority of the members has its data. If not, *If the record or a majority of the
disks is lost* says how to go on.

## Vacuum under failover

- **The leader** uses the lowest position the other members have reported in this
  term. One not heard from counts as 0.
- **Another node** uses the highest value any leader has sent it since it started,
  and 0 before the first and after the directory is swapped.

A majority is not enough here. The member left out would miss a delete.

**A node that is being added counts here too**, at 0 until the leader has given it
a copy that was begun after the call, then at the end of that copy, and then at
what it reports in pulls that the leader accepts. A further copy does not raise
it: until a pull says so, the node may still have the directory it had.

## Adding and removing members

The list is in the record, so no node can disagree about it. The leader changes it,
one node at a time.

**Two lists that differ by one node have no two majorities without a node in
common.** So a commit that a majority of one list holds is found by a majority of
the other, in *Choosing a leader*. That says nothing of lists that differ by two.
Hence the rule for every change:

> **The leader changes the list only when a majority of the present one holds its own
> marker and everything up to its committed position.**

What was committed under earlier lists is then on a majority of this one, and the
next list is one node away from it. Raft changes its members one at a time for the
same reason, and needs an entry of the leader's own term committed first as well
[8, §4.1; 9]. There the list is an entry of the log, and is in force where that
is. Here it is in the record.

**A second condition keeps the cluster going:** a majority of the *next* list holds
the same. Otherwise a removal could leave a leader that can neither commit nor
change the list again: with A and B holding everything and C far behind, removing B
leaves two nodes of which one lacks a commit, and if that one is gone it never
catches up.

The steps of a change. One runs at a time, and it ends only when its swap is
settled:

1. The call waits for the change before it. Then the leader reads the record, and
   looks whether this change is there already.
2. It waits until both conditions hold, counted on that list and the next. Under
   load a node that stays may always be a little behind. So once a majority of the
   next list holds what was committed when the call was made, the leader takes no
   new plan until that majority has the rest, for a quarter of `leader_timeout` at
   most. If that is not enough, it takes plans again, and tries again after as
   long.
3. It swaps, on the version that it read. When the swap is settled, it reads the
   record again. The timeout of a call ends the call, not this.
4. The call answers `Done` when the leader counts on the new list, and a majority of
   that holds its marker and everything up to its committed position.

Until it has read the new list the leader goes on with the old one, and so may
count on a list that is one change behind. That is safe, by the same argument. A
leader that has been replaced and does not know it may be further behind. It
commits nothing that a later leader lacks: a majority of its last list, or of the
next one, has promised the later term.

- **Commits, confirmations and `leader_timeout` are counted on the leader's list
  only.** A node confirms a term if it has data and is in that term, whether it
  knows that it is a member or not.
- A committed position never goes back. If a majority of a new list has reached
  less, it waits where it is.

### Adding a node

The operator starts the node with an id that is not in the list, and calls
`add_member` on the leader. The two can come in any order.

1. The leader notes that the node is being added, one node at a time: a call for a
   second one waits. This is in memory: after another leader takes over, the call
   has to be made again, and starts again.
2. **The node fetches a copy, whatever its directory holds.** The leader refuses
   its pulls until it has given it a copy that was begun after step 1, and then
   any below the end of the first such copy. The node may have been a member
   before. While it was out, nothing held back vacuum for it, and nothing in its
   directory shows that.
3. It follows like any other node, and shows what is committed. It is in no
   majority: it is asked for no promise, and cannot be named.
4. When it is close, as in step 1 of *Handing over to a chosen node*, the leader
   makes the change.

A majority of four nodes is three. So the node is added when it has its data and not
before: with one of the three others away, commits would stop until the copy is
complete.

### Removing a node

`remove_member` on the leader makes the change. The node may be running or gone.

- **If the node is being added, that ends first.** The leader begins no new swap to
  add it. One that is not answered yet is settled as above, and if the node is a
  member then, it is removed.
- **When no swap is open, and the record read after that shows that the node is not
  a member, the leader forgets all it knows of it**: its position, and any copy it
  gave it. It refuses the node from then on, and vacuum does not wait for it. If it
  forgot earlier, a swap that lands late would add a node that has missed deletes.
- A plan that the leader has taken from the node is still answered. The refusal is
  `NotApplied` for a plan that was not taken, and `Unknown` for a `SETTLE`.
- The node reads the record when it is refused, sees that it is not a member, and
  closes its `DB`. Until it hears of it, it goes on showing what it showed.
- **To replace a machine under another id**, add the new one and remove the old
  one. Under the same id no change is needed (*A node on an abandoned history*).
- **A removed node can be added again**, running or not, by *Adding a node*, which
  begins with a copy. If another machine takes the id, the old one is stopped for
  good first.
- **Several nodes that are gone are removed one after another, the one that is
  furthest behind first.** In another order the second condition can answer
  `NotYet`. Then call `add_member` for that one, and after `Done` begin with the
  one that is furthest behind. This works even when no majority is left, if the
  leader still leads and had its marker on a majority before. If it had not,
  `NotYet` does not end. Then start empty machines under the ids of those that are
  gone. They are copied, and count.

## Starting to use failover

Failover is turned on in a cluster that already runs as `cluster_design.md`
describes, a new one included.

1. Stop the application's writes, and wait until every member has reached the
   leader's `position()`, or a majority if some cannot.
2. Stop every node. Then empty the directory of each member that has not reached
   that position. Remove what is beside it under the two names of a copy too, or
   the next open swaps it in.
3. Make the record with `Node::make_record`: the present leader, and the members.
4. Start the nodes with the store, and with `leader` and `members` empty.

Steps 1 and 2 are needed for two reasons. No marker from before is registered, so
until the first leader's is on a majority the other logs all rank the same, and
any of them may win: none may lack a commit. And a new leader needs promises from
a majority with data: with only one copy made, a leader that restarts could never
be replaced.

## Going back to a cluster without failover

1. Stop the application's writes. Wait until `catch_up()` has succeeded on every
   member, and then until all of them show the same `position()`. A member that is
   gone is not waited for. The leader's `position()` alone is not enough: one that
   was just named, or was replaced and does not know it, shows less than what was
   acknowledged.
2. Stop every node, and every other process that chooses leaders. Delete the record.
3. Go on at step 4 of *Replacing the leader by hand* with the node that is to lead,
   one of those that were waited for. A node that was not starts from an empty
   directory.

## Changing the settings and the version of a running cluster

Nodes are restarted one at a time, the followers first. The leader comes last, after
`hand_over`. A node is up again when its `state()` is `Following` or `Leading`.

- **`leader_timeout`** may differ between nodes.
- **The limits of keys, values and plans** can only grow. The leader refuses a
  node whose limits are lower than its own, not one whose limits are higher. A
  plan from such a node that is over the leader's limits is `NotApplied`. If a
  node with the new limits becomes the leader meanwhile, commits stop until a
  majority has them: go on with the restarts, and do not wait for a commit in
  between.
- **The protocol.** Every release speaks its own version and the one before. A
  request is answered in the version it came in, and one in an unknown version is
  refused with the versions that the receiver speaks. So a cluster moves by one
  version at a time.

## What the design rests on

- The store gives the latest record and a true compare-and-swap. The record is
  never restored from a backup, and is made again only with every node stopped: an
  older term lets an old leader back in.
- The engine's guarantees in `CONTRACT.md`: the same marker at a sequence means the
  same history up to it; a promotion's marker is durable before the mode changes;
  `ingest` is durable before it is visible; vacuum keeps every marker. And the row
  that `cluster_design.md` adds: a promotion's marker takes the sequence right after
  the node's position.
- A synced entry stays on its disk, or the whole disk is gone.
- No rule for safety uses a clock.

## If the record or a majority of the disks is lost

The cluster stops if there is no leader left and the record is gone, or no
majority of the members has its data any more. Only the operator can go on:

1. **Stop every node**, and every other process that chooses leaders. Open each
   one as `cluster_design.md` describes, without the store, as a follower of one
   that is not running, and read its `position()` and its `markers()`. Open one
   with a lost disk too: a complete copy beside its directory counts. If the
   record is there and a majority has data then, start the nodes again with the
   store.
2. **Choose a log**, in one of the two ways below.
3. **Delete the record**, if there is one, while every node is stopped. Go on at
   step 4 of *Replacing the leader by hand* with the chosen node, and start as in
   *Starting to use failover* with a new record. The members are those that are
   wanted from now on, the chosen node among them. **Any other node starts from an
   empty directory if it was not a member** by the record, or by both of the lists
   below if the record is gone: vacuum may not have waited for it.

Empty and copy one node after another in step 3: until a copy is complete, the
chosen node's disk may be the only one with a commit.

**If the record is there**, take the best log by *Which log is the best*, or the
next best if that one cannot be promoted. Commits may be lost here, and not only
with their disks: if the chosen log is not the best one, or does not hold the
newest marker of the record, another one may have an acknowledged commit that it
lacks. Look at both before a directory is removed.

**If the record is gone**, nothing says which markers were registered. What a
majority has in common does instead:

- Two logs are the same up to the end of the shorter one, or up to the first marker
  that only one of them has, without it. For each majority of the members, find how
  far all its logs are the same, and take the majority where that is the furthest.
- Choose the longest log of this majority. It may be that of a node which was just
  removed. An acknowledged commit is on a majority, and shares a node with this
  one. So either this one agrees past the commit, or that other majority would
  agree further.
- **The members here** are those of the list after the last `Done`, or of the one
  that was asked for since, whether that change was made or not: **of these two,
  the one with an odd number of nodes.** If none was asked for since, the other
  one is the list before the last change. A majority of the even list has a
  majority of the odd one in it, so every commit is on a majority of the odd one,
  whichever it was counted on. The reverse does not hold. If the list was never
  changed, it is the one, odd or even.
- So both lists have to be noted, and **the next change is asked for only after
  `Done`.** The opposite call may be made at any time, since the two lists stay
  the same.
- This needs the data of every member. If a minority has none, it is still safe
  when all the others are on one history: the longest of them holds every
  acknowledged commit. If they differ, the operator must choose, and may lose
  commits.
- If the chosen node cannot be promoted, or cannot be started as leader after
  that, or the others cannot reach it, do not go back to step 3 or step 1 of
  *Replacing the leader by hand*: no list says which of the other logs is good.
  Take the longest log among the other nodes of that majority.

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
- **It goes on.** With a majority up whose nodes all reach each other and the
  record, and no more failures, a commit succeeds within a bound that follows from
  the longest `leader_timeout`, also when a promotion takes longer than that.
- **Any `TermStore`** passes one set of tests for what this document asks of it: two
  swaps on one version, a read after a swap from another process, a lost answer.

Each rule that `model-check/failover` takes out one at a time is a mutation here.

## Limits of this design

- **An unplanned failover costs the old leader a full copy**, nearly always, if
  there were writes. Cutting its log back to the last common point would avoid it,
  and needs an engine feature that does not exist.
- **Every commit waits for a majority.** There is no weaker acknowledgement.
- **With links down there may be no leader that stays**, unless the nodes of some
  majority all reach each other and the record. Nothing is lost then.
- **The record grows** by one marker for each term that gets a leader.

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
   University, 2014. §4.1: members added and removed one at a time. §6.4: read-only
   queries after a round of heartbeats to a majority.
9. D. Ongaro. [Bug in single-server membership
    changes](https://groups.google.com/g/raft-dev/c/t4xj6dJTP6E). raft-dev, 2015. Why a
    leader must have an entry of its own term committed before it changes the list.

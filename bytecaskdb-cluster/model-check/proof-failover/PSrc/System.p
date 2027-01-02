// SPDX-License-Identifier: MIT
// bytecaskdb-cluster/docs/cluster_design.md, for any number of nodes, terms, writes,
// member lists and changes of them, marker pruning, controllers (choosers), restarts,
// lost disks and copies. ../failover checks more of the text, on a few nodes. Quotes
// are from the text, and *so* are the names of its sections.
//
// The verifier delivers any message in flight, in any order, or never. What goes between
// the store, the choosers and the nodes may also arrive again, any number of times. An
// answer or a swap: its handler may send itself the same one (`if ($) { send this, ... }`).
// Another request: its sender may send the same one again, or read the record again.
//
// Each handler is one atomic step: one swap of the store, one engine call, or one message
// handled under the node's mutex. What a node decides on its own is a message a World
// sends it.

// A change marker is a random id. What it is made of here is read by the proof only: the
// term it was written for, its sequence, and what it was written on. One that belongs to no
// term has that of the marker before it. The nodes and the choosers compare markers and look
// them up in the record.
type tMarker = (num: int, term: int, since: int, kept: int, past: int);

// A log is a map[int, tMarker], the marker in force at each sequence. A write is named by
// its marker and sequence: one node writes under a marker, and each sequence once (own_log
// and longest_log in Proof.p). Entry 0 is the end of the log that failover started with.
// Nothing is meant above the length that goes with a log.

// A member list is a number, one for each set of nodes. Every change gives it the next
// version: the record's present list is lists[ver].

enum tRole { FOLLOWER, PROMOTING, LEADING }

// The record: Raise, Name, Register, Change, Prune, and two readers. In eChange and
// ePrune, `at` and `majority` are ghosts.
event eRaise;
event eChooserReads: (c: Chooser);
event eNodeReads: (n: Node);
event eName: (term: int, leader: Node, majority: int, best: tMarker, at: int, pruned: int);
event eRegister: (term: int, leader: Node, marker: tMarker);
event eChange: (term: int, leader: Node, marker: tMarker, ver: int, wanted: int, at: int, majority: int);
event ePrune: (term: int, leader: Node, marker: tMarker, ver: int, at: int, majority: int, floor: int);
event eOpenTerm: (term: int, named: bool, registry: map[int, tMarker], pruned: int, members: int);
event eRecord: (term: int, named: bool, leader: Node, registered: bool, ver: int, members: int);
event eRegistered: (term: int, marker: tMarker, ver: int, members: int);

// Between a chooser and the nodes. `kept` is a ghost.
event ePromise: (term: int, c: Chooser);
event ePromised: (term: int, node: Node, len: int, log: map[int, tMarker], kept: int);

// Between the leader and the nodes. A slice carries the whole log; the node reads only
// `from` to `last`, as ingest does. One with `thrown` is what an ingest() that threw has left
// in the node's file. The number is a ghost: any copy begun since has that id or a higher one.
event ePull: (term: int, node: Node, at: int, marker: tMarker);
event eSlice: (term: int, from: int, last: int, log: map[int, tMarker], thrown: int);
event eCopy: (term: int, node: Node, id: int);
event eCopied: (term: int, id: int, len: int, log: map[int, tMarker]);

// The leader knows that its log is committed up to `at`, where `marker` is in force. It may
// tell so to anyone: the client whose write is at `at`, and with the committed position
// each node, which then shows what it has up to there. A client that got Unknown was told
// nothing, and the write is shown all the same. `ver` and `majority` are ghosts: the list it
// was counted on, and who held it.
event eAcknowledged: (term: int, marker: tMarker, at: int, ver: int, majority: int);

// What happens at any time.
event eAsk: (n: Node);
event eDecide: (majority: int);
event ePullNow: (l: Node);
event eCopyNow: (l: Node);
event eWrite;
event eResume;
event eCommit: (at: int, majority: int);
event eChangeNow: (at: int, majority: int, wanted: int);
event ePruneNow: (at: int, majority: int, floor: int);
event eRestart: (disk: bool);

// The registered markers go by term. The one of term T has T as its own (marker_le).
pure listed(registry: map[int, tMarker], m: tMarker): bool =
  m.term in registry && registry[m.term] == m;

// > [cluster] *Which log is the best*: "Its term comes first, and then the sequence up to which the log counts."
pure higher(term: int, at: int, thanTerm: int, thanAt: int): bool =
  term > thanTerm || (term == thanTerm && at > thanAt);

pure store(): Store;
pure client(): World;
pure first(): Node;       // the leader that the record is made with
pure origin(): tMarker;   // the marker in force where failover started, never registered

// The marker in force at sequence q of the log a marker was written on, and itself from
// its own sequence on. The proof holds for every such function, so for one in which
// `past` numbers the finite logs. That a node finds a marker for whatever log it has there
// is argued in Proof.p, not proven.
pure under(m: tMarker, q: int): tMarker;

// Which node draws an id. No two draw the same.
pure drew(n: Node, m: tMarker): bool;

// Whether node n is in majority q: a number for each list and each majority of it, and
// ofList() is that list.
pure isIn(q: int, n: machine): bool;
pure ofList(q: int): int;
// > [cluster] "Two lists that differ by one node have no two majorities without a node in common."
// That is all that is used, and meet() names the node.
pure near(a: int, b: int): bool;
pure meet(a: int, b: int): machine;

// What handlers test of a whole log, map or set. Each is a name for a condition, and all
// that is known of it is that where it is true the condition holds (Proof.p, the _is
// facts). Where it is false a handler does nothing, so the proof covers the names that are
// exactly their condition.

// The log a new marker is written on is log[0..len].
pure fits(m: tMarker, log: map[int, tMarker], len: int): bool;
// `next` is a[0..len], then b up to `last`.
pure joined(next: map[int, tMarker], a: map[int, tMarker], len: int, b: map[int, tMarker], last: int): bool;
// The registry has log[at], and nothing in log[at+1..len].
pure ranks(registry: map[int, tMarker], log: map[int, tMarker], len: int, at: int): bool;
// All of majority q is in the set.
pure voted(q: int, votes: set[machine]): bool;
// All of majority q but `self` has reported `at` or more.
pure held(q: int, self: machine, reported: map[machine, int], at: int): bool;
// The live TermRecord::markers registry after pruning terms 0 < t < floor.
pure pruned_registry(reg: map[int, tMarker], markers: map[int, tMarker], floor: int): bool;
// The ghosts `lost`, `lostBy` and `lostVer` after majority q of the list of version ver
// chose a leader for the rank (best, at).
pure loses(next: map[int, int], by: map[int, int], over: map[int, int],
           lost: map[int, int], lostBy: map[int, int], lostVer: map[int, int],
           markers: map[int, tMarker], q: int, ver: int, best: int, at: int): bool;

// Whoever uses the cluster, and whatever may happen to it. There is any number of these,
// and each sends one thing, to anyone. A local has no value until it is assigned, so what
// is sent is arbitrary. They are two machines, one for the record and the choosers and one
// for the nodes, because a step with many cases takes the verifier too long.
machine World {
  start state Acting {
    entry {
      var n: Node;
      var c: Chooser;
      var q: int;
      if (n is Node && c is Chooser) {
        if ($) { send store(), eRaise; }
        else if ($) { send store(), eChooserReads, (c=c,); }
        else if ($) { send store(), eNodeReads, (n=n,); }
        else if ($) { send c, eAsk, (n=n,); }
        else { send c, eDecide, (majority=q,); }
      }
    }
    ignore eAcknowledged;
  }
}
machine NodeWorld {
  start state Acting {
    entry {
      var n: Node;
      var o: Node;
      var i: int;
      var j: int;
      var q: int;
      var d: bool;
      if (n is Node && o is Node) {
        if ($) { send n, ePullNow, (l=o,); }
        else if ($) { send n, eCopyNow, (l=o,); }
        else if ($) { send n, eWrite; }
        else if ($) { send n, eResume; }
        else if ($) { send n, eCommit, (at=i, majority=q); }
        else if ($) { send n, eChangeNow, (at=i, majority=q, wanted=j); }
        else if ($) { send n, ePruneNow, (at=i, majority=q, floor=j); }
        else { send n, eRestart, (disk=d,); }
      }
    }
  }
}

// > [cluster] *The term record*: "Reads and swaps are linearizable"
// Each handler is one of them.
// > [cluster] "After Swapped::Unknown the caller sends the same swap again until the answer is Yes or No"
// > [cluster] "One of them has settled it then, and a late copy does nothing. Then it reads the record, where each change is recognised by its result."
// So each may arrive any number of times, and no answer is needed here.
machine Store {
  var term: int;
  var leaders: map[int, Node];     // the record's leader is leaders[term]; the rest is history
  // The registered markers (ghost history), and the origin for term 0.
  // The live record keeps term 0 and all terms >= floor, which is any one up to
  // prunedBefore, the term of the leader that pruned last.
  var markers: map[int, tMarker];
  var floor: int;
  var prunedBefore: int;
  var ver: int;
  var lists: map[int, int];        // the record's list is lists[ver]; the rest is history

  // Ghosts. What let the last Prune through: majority pruneBy of lists[pruneVer] held
  // markers[prunedBefore] up to pruneAt.
  var pruneAt: int;
  var pruneBy: int;
  var pruneVer: int;
  // Ghosts. What let the change to version v through: in term baseTerm[v], majority
  // baseBy[v] of the list before held its leader's marker and all up to baseAt[v].
  var baseTerm: map[int, int];
  var baseAt: map[int, int];
  var baseBy: map[int, int];
  // The rank the last leader was chosen for.
  var best: tMarker;
  var bestAt: int;
  // From lost[t] on, nothing under markers[t] can be acknowledged any more: majority
  // lostBy[t] has promised a higher term without having acknowledged it. That is a majority
  // of the list of version lostVer[t].
  var lost: map[int, int];
  var lostBy: map[int, int];
  var lostVer: map[int, int];

  start state Serving {
    // > [cluster] "term + 1, empty leader"
    // Anyone may do it at any time, on any version: the text allows it to fewer.
    on eRaise do {
      term = term + 1;
    }
    // > [cluster] "term has no leader" "sets leader"
    on eName do (m: (term: int, leader: Node, majority: int, best: tMarker, at: int, pruned: int)) {
      var next: map[int, int];
      var by: map[int, int];
      var over: map[int, int];
      if ($) { send this, eName, m; }
      if (m.term == term && !(term in leaders)
          && loses(next, by, over, lost, lostBy, lostVer, markers, m.majority, ver,
                   m.best.term, m.at)) {
        leaders[term] = m.leader;
        best = m.best;
        bestAt = m.at;
        lost = next;
        lostBy = by;
        lostVer = over;
      }
    }
    // > [cluster] "caller is leader, term has no marker"
    on eRegister do (m: (term: int, leader: Node, marker: tMarker)) {
      if ($) { send this, eRegister, m; }
      if (m.term == term && term in leaders && leaders[term] == m.leader && !(term in markers)) {
        markers[term] = m.marker;
        // Or the leader finds it in the record. Only itself changes the list in this term.
        send m.leader, eRegistered, (term=term, marker=m.marker, ver=ver, members=lists[ver]);
      }
    }
    // > [cluster] "caller is leader, markers[term] is registered"
    // > [cluster] "Execute the Change CAS on the read version"
    // With the same term, still with a marker, and the same list, the record is the one
    // it read. The leader finds the new list with eNodeReads. What the change had to wait
    // for was looked at by the leader (eChangeNow).
    on eChange do (m: (term: int, leader: Node, marker: tMarker, ver: int, wanted: int, at: int, majority: int)) {
      if ($) { send this, eChange, m; }
      if (m.term == term && term in leaders && leaders[term] == m.leader && term in markers
          && m.ver == ver) {
        ver = ver + 1;
        lists[ver] = m.wanted;
        baseTerm[ver] = m.term;
        baseAt[ver] = m.at;
        baseBy[ver] = m.majority;
      }
    }
    // > [cluster] "caller is leader, markers[term] is committed on a majority of members"
    // > [cluster] "removes all but the newest 32 entries from markers"
    // > [cluster] "So any number of the markers below T may go, and T's own may not."
    // How many are kept does not matter here.
    on ePrune do (m: (term: int, leader: Node, marker: tMarker, ver: int, at: int, majority: int, floor: int)) {
      if ($) { send this, ePrune, m; }
      if (m.term == term && term in leaders && leaders[term] == m.leader && term in markers
          && m.ver == ver && prunedBefore < term && floor <= m.floor && m.floor <= term) {
        floor = m.floor;
        prunedBefore = term;
        pruneAt = m.at;
        pruneBy = m.majority;
        pruneVer = ver;
      }
    }
    on eChooserReads do (m: (c: Chooser)) {
      var reg: map[int, tMarker];
      if (pruned_registry(reg, markers, floor)) {
        send m.c, eOpenTerm, (term=term, named=(term in leaders), registry=reg,
                              pruned=floor, members=lists[ver]);
      }
    }
    on eNodeReads do (m: (n: Node)) {
      send m.n, eRecord, (term=term, named=(term in leaders), leader=leaders[term],
                          registered=(term in markers), ver=ver, members=lists[ver]);
    }
  }
}

// > [cluster] *Choosing a leader and externalized liveness*: "Even if two controllers overlap briefly, Node and TermStore CAS preserve 100% of safety"
machine Chooser {
  var term: int;
  var registry: map[int, tMarker];
  var pruned: int;
  var members: int;
  var votes: set[machine];
  var found: bool;
  var leader: Node;    // the node it would name, if there is one, and its rank
  var best: tMarker;
  var bestAt: int;

  start state Choosing {
    // 1. It raised the term, or found one with no leader, and has the live markers of then.
    on eOpenTerm do (m: (term: int, named: bool, registry: map[int, tMarker], pruned: int, members: int)) {
      if ($) { send this, eOpenTerm, m; }
      if (!m.named) {
        term = m.term;
        registry = m.registry;
        pruned = m.pruned;
        members = m.members;
        votes = default(set[machine]);
        found = false;
      }
    }
    // > [cluster] "Ask every member in TermRecord::members to PROMISE(term)."
    // As often as it likes. It may ask others too, and even name one: only the majority matters here.
    on eAsk do (m: (n: Node)) {
      send m.n, ePromise, (term=term, c=this);
    }
    // > [cluster] *Which log is the best*: "Take the newest of the node's markers that TermRecord::markers holds."
    // > [cluster] "The log counts up to the next marker after that one, without it, or to its end if there is none."
    // `at` is that sequence. A log with no registered marker ranks by the origin.
    // > [cluster] "Name one node that ranks at least as high as a majority"
    // > [cluster] "those that promised and do not rank higher than it (itself counted) must form a majority of members."
    // It may be any such node, for any reason. So a promise that ranks higher than the one
    // it would name now may be taken in its place, or passed over, and then it does not
    // count. To name a lower one it begins again (eOpenTerm): promises may arrive in any
    // order, and again.
    on ePromised do (m: (term: int, node: Node, len: int, log: map[int, tMarker], kept: int)) {
      var at: int;
      var take: bool;
      if ($) { send this, ePromised, m; }
      if (m.term == term && ranks(registry, m.log, m.len, at)) {
        if (!found || (take && higher(m.log[at].term, at, best.term, bestAt))) {
          leader = m.node;
          best = m.log[at];
          bestAt = at;
          found = true;
        }
        if (!higher(m.log[at].term, at, best.term, bestAt)) {
          votes += (m.node);
        }
      }
    }
    // > [cluster] "Wait for promises from a majority of TermRecord::members for this term"
    on eDecide do (m: (majority: int)) {
      if (found && ofList(m.majority) == members && voted(m.majority, votes)) {
        send store(), eName, (term=term, leader=leader, majority=m.majority, best=best, at=bestAt,
                              pruned=pruned);
      }
    }
  }
}

machine Node {
  // On disk.
  var hasData: bool;
  var len: int;    // durable_sequence()
  var log: map[int, tMarker];

  // In memory.
  var term: int;
  var role: tRole;
  var reported: map[machine, int];
  var copying: int;  // the copy in progress, 0 for none
  // On the leader: the list it counts on, and its committed position.
  var members: int;
  var ver: int;
  var committedAt: int;

  // Ghosts.
  var num: int;                       // markers written: a node never draws an id again
  var own: bool;                      // its log ends under the last marker that it wrote
  var acked: map[tMarker, int];       // the furthest pull sent in the marker's own term
  var kept: int;                      // where the last copy ended
  var copies: int;                    // an id of a copy never repeats
  var copyTerm: int;                  // the term it was asked for in

  start state Running {
    // A node may read the record at any time, and the record may have moved on since.
    // > [cluster] *Becoming the leader*
    // > [cluster] "A leader reads the record every poll_interval, when it registers its marker, and before and after each membership change. It adopts the list it finds."
    // > [cluster] "It has one call to the record at a time, and uses the answer before making the next. The answer of a call that timed out or was abandoned is never used"
    // So its list never goes back: here it leaves out an older one that comes late.
    on eRecord do (m: (term: int, named: bool, leader: Node, registered: bool, ver: int, members: int)) {
      var marker: tMarker;
      if (m.term > term) {
        term = m.term;
        role = FOLLOWER;
        reported = default(map[machine, int]);
      } else if ($) {
        role = FOLLOWER;
        reported = default(map[machine, int]);
      }
      if (m.term == term && m.named && m.leader == this && !m.registered
          && role == FOLLOWER && hasData
          && drew(this, marker) && marker.num == num + 1 && marker.term == term
          && marker.since == len + 1 && marker.kept == kept
          && fits(marker, log, len)) {
        copying = 0;
        num = num + 1;
        len = len + 1;
        log[len] = marker;
        own = true;
        role = PROMOTING;
        send store(), eRegister, (term=term, leader=this, marker=marker);
      }
      if (m.term == term && role == LEADING && ver < m.ver) {
        ver = m.ver;
        members = m.members;
      }
    }
    // > [cluster] "Register the marker via compare-and-swap. Only then does the node lead."
    // It takes the list that it finds in the record then.
    on eRegistered do (m: (term: int, marker: tMarker, ver: int, members: int)) {
      if ($) { send this, eRegistered, m; }
      if (role == PROMOTING && m.term == term && m.marker == log[len]) {
        role = LEADING;
        reported = default(map[machine, int]);
        acked[log[len]] = len;
        members = m.members;
        ver = m.ver;
        committedAt = 0;
      }
    }
    // > [cluster] "A node adopts term first, and only then reads its position, markers, and local health"
    // > [cluster] "only nodes with data count"
    on ePromise do (m: (term: int, c: Chooser)) {
      if (m.term > term) {
        term = m.term;
        role = FOLLOWER;
        reported = default(map[machine, int]);
      }
      if (m.term == term && hasData) {
        send m.c, ePromised, (term=term, node=this, len=len, log=log, kept=kept);
      }
    }
    // > [cluster] *Following in a term*: "A node reads its term and its durable position (durable_sequence() and its marker there) together"
    // It counts for a commit only at or above the marker of the term it is sent in. Under
    // a marker that the node wrote itself, for a promotion or when it called resume(), it
    // acknowledges nothing: no other node leads with that one.
    on ePullNow do (m: (l: Node)) {
      if (role == FOLLOWER && hasData) {
        send m.l, ePull, (term=term, node=this, at=len, marker=log[len]);
        if (log[len].term == term && !drew(this, log[len])
            && (!(log[len] in acked) || acked[log[len]] < len)) {
          acked[log[len]] = len;
        }
      }
    }
    // The answer that a node has forked is left out: it may ask for a copy at any time.
    on ePull do (m: (term: int, node: Node, at: int, marker: tMarker)) {
      var last: int;
      if (role == LEADING && m.term == term && m.at <= len && log[m.at] == m.marker) {
        if (!(m.node in reported) || reported[m.node] < m.at) {
          reported[m.node] = m.at;
        }
        if (m.at <= last && last <= len) {
          send m.node, eSlice, (term=term, from=m.at, last=last, log=log, thrown=0);
        }
      }
    }
    // ingest() checks that the slice's marker is this node's at the lower of the two ends.
    // > [cluster] "a slice already inside ingest() may finish"
    // > [cluster] "If a copy is given up before the swap begins, rename .copy-ready back to .copy-staging and fsync the parent before leading, ingesting, or resuming."
    // So also if ingest() throws. Then entries of the slice may be in the file, up to `upto`
    // here, and resume() or an open finds them later, whatever the node has promised since. It
    // may have begun another copy too, and finding them does not end that one. The slice itself
    // does not arrive again then: the node pulls again.
    on eSlice do (m: (term: int, from: int, last: int, log: map[int, tMarker], thrown: int)) {
      var next: map[int, tMarker];
      var upto: int;
      var throws: bool;
      if (role == FOLLOWER && hasData && m.term <= term && m.from <= len && len < upto
          && upto <= m.last && m.log[len] == log[len]
          && joined(next, log, len, m.log, upto)) {
        if (m.thrown == 0) { copying = 0; }
        if (m.thrown == 0 && throws) {
          send this, eSlice, (term=m.term, from=m.from, last=m.last, log=m.log, thrown=copies + 1);
        } else {
          log = next;
          len = upto;
          own = false;
          if ($) { send this, eSlice, m; }
        }
      } else if ($) { send this, eSlice, m; }
    }
    // > [cluster] "If the engine fails on a follower, the node calls resume() automatically (retrying until healthy)"
    // What had reached the file when the engine failed is there again, and that is more than
    // the node said it holds if it has promised a term in between: a part of a slice (eSlice),
    // a write that this node made while it led, or the marker of a promotion that failed. An
    // open finds them too. That marker is like one of no term, since nobody registers it.
    // > [cluster] "A leader never writes after resume(). The engine starts a new history then, with a marker that belongs to no term."
    // Here a follower may get one all the same, and a write as well, at any time and whether
    // its engine failed or not. None of it gives up a copy.
    on eResume do {
      var marker: tMarker;
      if (role == FOLLOWER && hasData) {
        if ($) {
          if (own) {
            log[len + 1] = log[len];
            len = len + 1;
          }
        } else if (drew(this, marker) && marker.num == num + 1 && marker.term == log[len].term
            && marker.since == len + 1 && marker.kept == kept && fits(marker, log, len)) {
          num = num + 1;
          len = len + 1;
          log[len] = marker;
          own = true;
        }
      }
    }
    on eWrite do {
      if (role == LEADING) {
        log[len + 1] = log[len];
        len = len + 1;
        acked[log[len]] = len;
      }
    }
    // > [cluster] *When a commit counts*: "A commit is acknowledged once a majority of members holds it (the leader included), and that majority also holds the leader's own marker."
    // > [cluster] "Commits and confirmations are counted on the leader's list only."
    // > [cluster] "A committed position never goes back. If a majority of a new list has reached less, it waits where it is."
    on eCommit do (m: (at: int, majority: int)) {
      if (role == LEADING && 0 <= m.at && m.at <= len && log[m.at] == log[len]
          && ofList(m.majority) == members && held(m.majority, this, reported, m.at)) {
        send client(), eAcknowledged, (term=term, marker=log[len], at=m.at, ver=ver, majority=m.majority);
        if (committedAt < m.at) { committedAt = m.at; }
      }
    }
    // > [cluster] *Adding and removing members*: "The leader changes the list only when a majority of the present one holds its own marker and everything up to its committed position."
    // > [cluster] "A second condition preserves liveness: a majority of the next list holds the same"
    // The second condition is left out: a leader that waits for it as well does nothing that
    // this one may not do. Which node comes or goes, and whether it has caught up, does not
    // matter here either. Nor does it whether the leader has read the record just before: a
    // swap on an old version does nothing.
    on eChangeNow do (m: (at: int, majority: int, wanted: int)) {
      if (role == LEADING && near(members, m.wanted)
          && 0 <= m.at && m.at <= len && log[m.at] == log[len]
          && committedAt <= m.at
          && ofList(m.majority) == members && held(m.majority, this, reported, m.at)) {
        send store(), eChange, (term=term, leader=this, marker=log[len], ver=ver, wanted=m.wanted,
                                at=m.at, majority=m.majority);
      }
    }
    // > [cluster] *The term record*: "Once the leader of term T knows that its own registered marker M_T is held by a majority of members"
    // It may prune markers of earlier terms from the live record, all or some.
    on ePruneNow do (m: (at: int, majority: int, floor: int)) {
      if (role == LEADING && 0 <= m.at && m.at <= len && log[m.at] == log[len]
          && ofList(m.majority) == members && held(m.majority, this, reported, m.at)) {
        send store(), ePrune, (term=term, leader=this, marker=log[len], ver=ver,
                               at=m.at, majority=m.majority, floor=m.floor);
      }
    }
    // > [cluster] *A node on an abandoned history*: "The copy comes from the leader of the term the node is in when it begins. It is given up for good if the node restarts before completion, begins a promotion, or gets an entry via ingest() or resume()."
    // The swap is one step. The node may ask for a new copy, or again for the one in
    // progress.
    // > [cluster] "To save time it is also abandoned if another leader registers or the copy stalls."
    // Here it may be abandoned, and may as well be finished.
    on eCopyNow do (m: (l: Node)) {
      if (role == FOLLOWER) {
        if (copying == 0) {
          copies = copies + 1;
          copying = copies;
          copyTerm = term;
        } else if ($) {
          copies = copies + 1;
          copying = copies;
          copyTerm = term;
        }
        send m.l, eCopy, (term=copyTerm, node=this, id=copying);
      }
    }
    on eCopy do (m: (term: int, node: Node, id: int)) {
      if (role == LEADING && m.term == term) {
        send m.node, eCopied, (term=term, id=m.id, len=len, log=log);
      }
    }
    // > [cluster] "A higher term with the same leader does not end it."
    // > [cluster] "A copy is of one directory"
    // Nor does any other here. What is copied is fixed when the copy begins. The message
    // arrives whatever has become of either node's term and role: the node that gave it may
    // no longer lead.
    on eCopied do (m: (term: int, id: int, len: int, log: map[int, tMarker])) {
      if ($) { send this, eCopied, m; }
      if (copying != 0 && m.id == copying) {
        hasData = true;
        log = m.log;
        len = m.len;
        kept = m.len;
        own = false;
        copying = 0;
      }
    }
    // > [cluster] "a node reads the record before it sends or answers anything."
    // `disk`: it still has one.
    on eRestart do (m: (disk: bool)) {
      role = FOLLOWER;
      reported = default(map[machine, int]);
      copying = 0;
      term = store().term;
      if (!m.disk) {
        hasData = false;
        len = 0;
        log[0] = origin();
        own = false;
        kept = 0;
      }
    }
  }
}

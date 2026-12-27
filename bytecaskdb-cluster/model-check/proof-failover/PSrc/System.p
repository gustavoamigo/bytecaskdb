// SPDX-License-Identifier: MIT
// bytecaskdb-cluster/docs/failover_design.md, for any number of nodes, terms, writes,
// member lists and changes of them, choosers, restarts, lost disks and copies. ../failover
// checks more of the text, on a few nodes. Quotes are from the text, and *so* are the names
// of its sections.
//
// The verifier delivers any message in flight, in any order, or never. What goes between
// the store, the choosers and the nodes may also arrive again, any number of times. An
// answer: its handler may send itself the same one (`if ($) { send this, ... }`). A request:
// its sender may send the same one again, or read the record again. Only eRegister is sent
// once: a second one finds the marker and does nothing.
//
// Each handler is one atomic step: one swap of the store, one engine call, or one message
// handled under the node's mutex. What a node decides on its own is a message the World
// sends it.

// A change marker is a random id. What it is made of here is read by the proof only: the
// term it was written for, its sequence, and what it was written on. The nodes and the
// choosers compare markers and look them up in the record.
type tMarker = (num: int, term: int, since: int, kept: int, past: int);

// A log is a map[int, tMarker], the marker in force at each sequence. A write is named by
// its marker and sequence: one node writes under a marker, and each sequence once (own_log
// and longest_log in Proof.p). Entry 0 is the end of the log that failover started with.
// Nothing is meant above the length that goes with a log.

// A member list is a number, one for each set of nodes. Every change gives it the next
// version: the record's present list is lists[ver].

enum tRole { FOLLOWER, PROMOTING, LEADING }

// The record: Raise, Name, Register, Change, and two readers. In eChange, `at` and
// `majority` are ghosts.
event eRaise;
event eChooserReads: (c: Chooser);
event eNodeReads: (n: Node);
event eName: (term: int, leader: Node, majority: int, best: tMarker, at: int);
event eRegister: (term: int, leader: Node, marker: tMarker);
event eChange: (term: int, leader: Node, marker: tMarker, ver: int, wanted: int, at: int, majority: int);
event eOpenTerm: (term: int, named: bool, registry: map[int, tMarker], members: int);
event eRecord: (term: int, named: bool, leader: Node, registered: bool);
event eRegistered: (term: int, marker: tMarker, ver: int, members: int);
event eChanged: (term: int, ver: int, members: int);

// Between a chooser and the nodes. `kept` is a ghost.
event ePromise: (term: int, c: Chooser);
event ePromised: (term: int, node: Node, len: int, log: map[int, tMarker], kept: int);

// Between the leader and the nodes. A slice carries the whole log; the node reads only
// `from` to `last`, as ingest does.
event ePull: (term: int, node: Node, at: int, marker: tMarker);
event eSlice: (term: int, from: int, last: int, log: map[int, tMarker]);
event eCopy: (term: int, node: Node, id: int);
event eCopied: (term: int, id: int, len: int, log: map[int, tMarker]);

// commit() returned Committed: the write at `at` under `marker`. `ver` and `majority`
// are ghosts: the list it was counted on, and who held it.
event eAcknowledged: (term: int, marker: tMarker, at: int, ver: int, majority: int);

// What happens at any time.
event eAsk: (n: Node);
event eDecide: (majority: int);
event ePullNow: (l: Node);
event eCopyNow: (l: Node);
event eWrite;
event eCommit: (at: int, majority: int);
event eChangeNow: (at: int, majority: int, wanted: int);
event eRestart: (disk: bool);

// The registered markers go by term. The one of term T has T as its own (marker_le).
pure listed(registry: map[int, tMarker], m: tMarker): bool =
  m.term in registry && registry[m.term] == m;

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
// The two lists differ by one node at most. "Two lists that differ by one node have no two
// majorities without a node in common." That is all that is used, and meet() names the node.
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
// The ghosts `lost`, `lostBy` and `lostVer` after majority q of the list of version ver
// chose a leader for the rank (best, at).
pure loses(next: map[int, int], by: map[int, int], over: map[int, int],
           lost: map[int, int], lostBy: map[int, int], lostVer: map[int, int],
           markers: map[int, tMarker], q: int, ver: int, best: int, at: int): bool;

// Whoever uses the cluster, and whatever may happen to it. There is any number of these,
// and each sends one thing, to anyone. A local has no value until it is assigned, so what
// is sent is arbitrary.
machine World {
  start state Acting {
    entry {
      var n: Node;
      var o: Node;
      var c: Chooser;
      var i: int;
      var j: int;
      var q: int;
      var d: bool;
      if (n is Node && o is Node && c is Chooser) {
        if ($) { send store(), eRaise; }
        else if ($) { send store(), eChooserReads, (c=c,); }
        else if ($) { send store(), eNodeReads, (n=n,); }
        else if ($) { send c, eAsk, (n=n,); }
        else if ($) { send c, eDecide, (majority=q,); }
        else if ($) { send n, ePullNow, (l=o,); }
        else if ($) { send n, eCopyNow, (l=o,); }
        else if ($) { send n, eWrite; }
        else if ($) { send n, eCommit, (at=i, majority=q); }
        else if ($) { send n, eChangeNow, (at=i, majority=q, wanted=j); }
        else { send n, eRestart, (disk=d,); }
      }
    }
    ignore eAcknowledged;
  }
}

// *The term record*: "Reads and swaps are linearizable". Each handler is one of them.
machine Store {
  var term: int;
  var leaders: map[int, Node];     // the record's leader is leaders[term]; the rest is history
  // The registered markers, and the origin for term 0.
  var markers: map[int, tMarker];
  var ver: int;
  var lists: map[int, int];        // the record's list is lists[ver]; the rest is history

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
    // Raise, allowed always: "`term + 1`, no leader".
    on eRaise do {
      term = term + 1;
    }
    // Name, allowed when "the term has no leader": "sets the leader".
    on eName do (m: (term: int, leader: Node, majority: int, best: tMarker, at: int)) {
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
    // Register, allowed when "the caller is the leader, and the term has no marker".
    on eRegister do (m: (term: int, leader: Node, marker: tMarker)) {
      if (m.term == term && term in leaders && leaders[term] == m.leader && !(term in markers)) {
        markers[term] = m.marker;
        // Or the leader finds it in the record, after `Unknown`.
        send m.leader, eRegistered, (term=term, marker=m.marker, ver=ver, members=lists[ver]);
      }
    }
    // Change, allowed when "the caller is the leader, and its marker is registered". "A
    // change is a compare-and-swap on the record that was read, so one that arrives after
    // another was made does nothing." The rest was looked at by the leader (eChangeNow).
    on eChange do (m: (term: int, leader: Node, marker: tMarker, ver: int, wanted: int, at: int, majority: int)) {
      if (m.term == term && term in leaders && leaders[term] == m.leader && term in markers
          && m.ver == ver) {
        ver = ver + 1;
        lists[ver] = m.wanted;
        baseTerm[ver] = m.term;
        baseAt[ver] = m.at;
        baseBy[ver] = m.majority;
        // Or the leader finds it in the record: "After `No` or `Unknown` it reads the
        // record again and takes the list it finds."
        send m.leader, eChanged, (term=m.term, ver=ver, members=m.wanted);
      }
    }
    on eChooserReads do (m: (c: Chooser)) {
      send m.c, eOpenTerm, (term=term, named=(term in leaders), registry=markers,
                            members=lists[ver]);
    }
    on eNodeReads do (m: (n: Node)) {
      send m.n, eRecord, (term=term, named=(term in leaders), leader=leaders[term],
                          registered=(term in markers));
    }
  }
}

// *Choosing a leader*: "Any node may do this, or a separate process, or several at once."
machine Chooser {
  var term: int;
  var registry: map[int, tMarker];
  var members: int;
  var votes: set[machine];
  var found: bool;
  var leader: Node;    // the best report so far, if one was found: the node, and its rank
  var best: tMarker;
  var bestAt: int;

  start state Choosing {
    // 1. It raised the term, or found one with no leader, and has the markers of then.
    on eOpenTerm do (m: (term: int, named: bool, registry: map[int, tMarker], members: int)) {
      if ($) { send this, eOpenTerm, m; }
      if (!m.named) {
        term = m.term;
        registry = m.registry;
        members = m.members;
        votes = default(set[machine]);
        found = false;
      }
    }
    // 2. "Ask every member to promise the term", as often as it likes. It may ask others
    // too, and even name one: only the majority matters here.
    on eAsk do (m: (n: Node)) {
      send m.n, ePromise, (term=term, c=this);
    }
    // *Which log is the best*. `at` is the last sequence of the newest registered marker.
    // "A marker that is not in the record counts for nothing, and neither does any entry
    // from it on." A log with no registered marker ranks by the origin.
    on ePromised do (m: (term: int, node: Node, len: int, log: map[int, tMarker], kept: int)) {
      var at: int;
      if ($) { send this, ePromised, m; }
      if (m.term == term && ranks(registry, m.log, m.len, at)) {
        if (!found || m.log[at].term > best.term || (m.log[at].term == best.term && at > bestAt)) {
          leader = m.node;
          best = m.log[at];
          bestAt = at;
          found = true;
        }
        votes += (m.node);
      }
    }
    // 3 and 4. "Wait for promises from a majority, all for this term. The majority is of the
    // members in the record of this term". "Name the best".
    on eDecide do (m: (majority: int)) {
      if (found && ofList(m.majority) == members && voted(m.majority, votes)) {
        send store(), eName, (term=term, leader=leader, majority=m.majority, best=best, at=bestAt);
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
  // On the leader: the list it counts on, and how far it has acknowledged in this term.
  var members: int;
  var ver: int;
  var answered: int;

  // Ghosts.
  var num: int;                       // markers written: a node never draws an id again
  var acked: map[tMarker, int];       // the furthest pull sent in the marker's own term
  var kept: int;                      // where the last copy ended
  var copies: int;                    // an id of a copy never repeats
  var copyTerm: int;                  // the term it was asked for in

  start state Running {
    // *Adopting a term*, and *Becoming the leader*, 1 and 2, if this node is named. The
    // record may have moved on since it was read.
    on eRecord do (m: (term: int, named: bool, leader: Node, registered: bool)) {
      var marker: tMarker;
      if (m.term > term) {
        term = m.term;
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
        role = PROMOTING;
        send store(), eRegister, (term=term, leader=this, marker=marker);
      }
    }
    // 3. "Register the marker. Only then does the node lead." "The leader takes the list
    // from the record when it registers its marker".
    on eRegistered do (m: (term: int, marker: tMarker, ver: int, members: int)) {
      if ($) { send this, eRegistered, m; }
      if (role == PROMOTING && m.term == term && m.marker == log[len]) {
        role = LEADING;
        reported = default(map[machine, int]);
        acked[log[len]] = len;
        members = m.members;
        ver = m.ver;
        answered = 0;
      }
    }
    // "A node adopts the term first, and only then reads its position and its markers."
    // "Only nodes with data count."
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
    // *Following in a term*: "reads its term and its position together and sends both. That
    // pull is its only acknowledgement." It counts for a commit only at or above the
    // marker of the term it is sent in. A node that wrote a marker for this term is its
    // leader, and has nobody to pull from.
    on ePullNow do (m: (l: Node)) {
      if (role == FOLLOWER && hasData && !(log[len].term == term && drew(this, log[len]))) {
        send m.l, ePull, (term=term, node=this, at=len, marker=log[len]);
        if (log[len].term == term && (!(log[len] in acked) || acked[log[len]] < len)) {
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
          send m.node, eSlice, (term=term, from=m.at, last=last, log=log);
        }
      }
    }
    // ingest() checks that the slice's marker is this node's at the lower of the two ends.
    // "a slice already inside `ingest()` may finish": any slice of a lower term, here.
    on eSlice do (m: (term: int, from: int, last: int, log: map[int, tMarker])) {
      var next: map[int, tMarker];
      if ($) { send this, eSlice, m; }
      if (role == FOLLOWER && hasData && m.term <= term && m.from <= len && len < m.last
          && m.log[len] == log[len]
          && joined(next, log, len, m.log, m.last)) {
        log = next;
        len = m.last;
        copying = 0;
      }
    }
    on eWrite do {
      if (role == LEADING) {
        log[len + 1] = log[len];
        len = len + 1;
        acked[log[len]] = len;
      }
    }
    // *When a commit counts*: "once a majority holds it, the leader included, and that
    // majority also holds the leader's own marker." "A commit and a confirmation are counted
    // on the leader's list only."
    on eCommit do (m: (at: int, majority: int)) {
      if (role == LEADING && 0 <= m.at && m.at <= len && log[m.at] == log[len]
          && ofList(m.majority) == members && held(m.majority, this, reported, m.at)) {
        send client(), eAcknowledged, (term=term, marker=log[len], at=m.at, ver=ver, majority=m.majority);
        if (answered < m.at) { answered = m.at; }
      }
    }
    // *Adding and removing members*: "The leader changes the list only when a majority of
    // the present one holds its own marker and everything it has acknowledged." Which node
    // comes or goes, and whether it has caught up, does not matter here.
    on eChangeNow do (m: (at: int, majority: int, wanted: int)) {
      if (role == LEADING && near(members, m.wanted)
          && 0 <= m.at && m.at <= len && log[m.at] == log[len]
          && answered <= m.at
          && ofList(m.majority) == members && held(m.majority, this, reported, m.at)) {
        send store(), eChange, (term=term, leader=this, marker=log[len], ver=ver, wanted=m.wanted,
                                at=m.at, majority=m.majority);
      }
    }
    // It "goes on with it until it knows that a change was made."
    on eChanged do (m: (term: int, ver: int, members: int)) {
      if ($) { send this, eChanged, m; }
      if (role == LEADING && m.term == term && ver < m.ver) {
        ver = m.ver;
        members = m.members;
      }
    }
    // *A node on an abandoned history*: "The copy comes from the leader of the node's
    // current term. It is given up if the node restarts before it is complete, is about
    // to lead, or ingests an entry." The swap is one step. It may ask for a new copy, or
    // again for the one in progress.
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
    on eCopied do (m: (term: int, id: int, len: int, log: map[int, tMarker])) {
      if ($) { send this, eCopied, m; }
      if (copying != 0 && m.id == copying) {
        hasData = true;
        log = m.log;
        len = m.len;
        kept = m.len;
        copying = 0;
      }
    }
    // "It reads the record before it answers or sends anything." `disk`: it still has one.
    on eRestart do (m: (disk: bool)) {
      role = FOLLOWER;
      reported = default(map[machine, int]);
      copying = 0;
      term = store().term;
      if (!m.disk) {
        hasData = false;
        len = 0;
        log[0] = origin();
        kept = 0;
      }
    }
  }
}

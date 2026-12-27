// SPDX-License-Identifier: MIT
// What System.p keeps true. Lemmas first, then the promises (Theorems leader_complete and
// safety).
//
// Proven, for any number of nodes, terms, writes, choosers, restarts, lost disks and
// copies, with messages lost, late and in any order. Of every write whose commit() returned
// Committed:
//   A1_before, A1_in_log      it is in the log on which every later leader that registered
//                             wrote its marker;
//   A1_reached, A1_leading    it is in the log of every node that leads in its term or a
//                             later one, for as long as that node leads;
//   A1_one_history            any two of them are in one history: the log of the one with the
//                             higher sequence has the other.
// So "every later leader has every acknowledged commit". That is all.
//
// Not proven:
//   - vacuum and its bound: that no node drops an entry which another one still needs;
//   - reads: what a node shows, snapshot(), wait(), the committed position a leader sends;
//   - catch_up(), the confirmation of a term, and what is answered to a refused plan;
//   - Unknown, Conflict, TooOld and NotApplied, sessions, and that a plan is applied once;
//   - the steps of a copy: two names, renames and syncs. Here a swap is one step;
//   - an engine that fails, and resume(). A leader that steps down for it can only raise
//     the term here;
//   - what the operator does: the record lost, a majority of the disks lost, a change of
//     `members`, the first start;
//   - that anything ends: a node is ever chosen, a commit is ever acknowledged.
// The failover model checks most of these on small instances, ../proof-outcomes the sessions
// and catch_up() of a single leader.
//
// Assumed. Each init-condition below, and the solver is not asked whether they agree:
//   1. there is one record, and reads and swaps of it are linearizable. The leader it is
//      made with is a node;
//   2. no two nodes draw the same marker (drew). A node does not draw one twice, because it
//      counts them;
//   3. any two majorities share a node (isIn, meet). Nothing is counted;
//   4. a marker stands for a finite history (under, and the history_ facts);
//   5. the names for a condition on a whole log, map or set (fits, joined, ranks, voted,
//      held, loses) hold only where the condition does;
//   6. failover starts as in *Starting to use failover*: term 1, a leader, no marker, and
//      each node with the log of that leader or without data;
//   7. every other field starts at its default, or the proof does not care how.
// And by the way System.p is written:
//   - one process per node id, and a disk that keeps what was synced or loses all of it;
//   - a restart reads the record and adopts its term in one step, before anything else;
//   - a step of the record, of a chooser or of a node is not interrupted.
// Two things are argued and not proven:
//   - 1 to 7 do not contradict each other. run.py shows only that the solver does not
//     derive `false` from them;
//   - 4 and 5 hide no run. A node is promoted, a slice ingested and a leader named only
//     where the marker, the joined log or the ghosts that the step asks for exist. They do:
//     let `past` number the finite logs, and each name be exactly its condition. The proof
//     is for every choice of these functions, so for that one, and there a promotion always
//     finds a marker for its log.
//
// Read it with run.py's unsound_uses(): `using` assumes a lemma after the step as well
// as before it, so each line of the Proof names only what is proven above it.

// The configuration: one store, one client, any number of nodes and choosers.
init-condition store() is Store && client() is World && first() is Node;
init-condition forall (s: Store) :: s == store();

// No two nodes draw the same id. Two majorities share a node.
init-condition forall (a: Node, b: Node, m: tMarker) :: drew(a, m) && drew(b, m) ==> a == b;
init-condition forall (a: int, b: int) :: isIn(a, meet(a, b)) && isIn(b, meet(a, b));

// The conditions System.p names.
pure fits_is(): bool = forall (m: tMarker, log: map[int, tMarker], len: int) :: fits(m, log, len) ==>
  (forall (q: int) :: (0 <= q && q <= len ==> under(m, q) == log[q]) && (len < q ==> under(m, q) == m));
pure joined_is(): bool =
  forall (next: map[int, tMarker], a: map[int, tMarker], len: int, b: map[int, tMarker], last: int) ::
    joined(next, a, len, b, last) ==> (forall (q: int) ::
      (0 <= q && q <= len ==> next[q] == a[q]) && (len < q && q <= last ==> next[q] == b[q]));
pure ranks_is(): bool = forall (registry: map[int, tMarker], log: map[int, tMarker], len: int, at: int) ::
  ranks(registry, log, len, at) ==> 0 <= at && at <= len && listed(registry, log[at])
    && (forall (q: int) :: at < q && q <= len ==> !listed(registry, log[q]));
pure voted_is(): bool = forall (q: int, votes: set[machine]) :: voted(q, votes) ==>
  (forall (n: machine) :: isIn(q, n) ==> n in votes);
pure held_is(): bool = forall (q: int, self: machine, reported: map[machine, int], at: int) ::
  held(q, self, reported, at) ==>
    (forall (n: machine) :: isIn(q, n) ==> n == self || (n in reported && reported[n] >= at));
// Under every marker of a term above `best` all is lost, under best's all after `at`, or
// what was before, and the rest stays.
pure loses_is(): bool = forall (next: map[int, int], by: map[int, int], lost: map[int, int],
    lostBy: map[int, int], markers: map[int, tMarker], q: int, best: int, at: int) ::
  loses(next, by, lost, lostBy, markers, q, best, at) ==>
    (forall (t: int) :: t in next ==> (t in lost && next[t] == lost[t] && by[t] == lostBy[t])
      || (by[t] == q && t in markers && t > best && next[t] == markers[t].since)
      || (by[t] == q && t == best && next[t] == at + 1))
    && (forall (t: int) :: t in markers && t > best ==> t in next && next[t] == markers[t].since)
    && (forall (t: int) :: t in lost && t <= best ==> t in next && next[t] <= lost[t])
    && best in next && next[best] <= at + 1;
init-condition fits_is() && joined_is() && ranks_is() && voted_is() && held_is() && loses_is();

// A marker stands for a finite history: the origin alone, or an id on top of a history, at
// a later sequence than its last marker and of the same term or a higher one. These are
// what reading a history gives. A log is a history at every step (Lemma logs), so a
// promotion should always find a marker for it. That is an argument, not a goal below.
pure history_since(): bool = forall (m: tMarker, q: int) :: 0 <= q ==>
  under(m, q).since <= q && (0 <= m.since ==> 0 <= under(m, q).since);
pure history_self(): bool = forall (m: tMarker, q: int) :: m.since <= q ==> under(m, q) == m;
pure history_below(): bool = forall (m: tMarker, q: int, r: int) :: 0 <= r && r <= q ==>
  under(under(m, q), r) == under(m, r);
pure history_term(): bool = forall (m: tMarker, q: int, r: int) :: 0 <= r && r <= q ==>
  under(m, r).term <= under(m, q).term;
pure history_run(): bool = forall (m: tMarker, q: int, r: int) :: 0 <= r && r <= q && under(m, q).since <= r ==>
  under(m, r) == under(m, q);
init-condition history_since() && history_self() && history_below() && history_term()
  && history_run();
init-condition origin().term == 0 && origin().since == 0 && origin().num == 0;

// *Starting to use failover*: the record has term 1, a leader and no marker. A node has the
// log of that leader, or no data.
init-condition store().term == 1
  && (forall (t: int) :: t in store().leaders == (t == 1)) && store().leaders[1] == first()
  && (forall (t: int) :: t in store().markers == (t == 0)) && store().markers[0] == origin()
  && (forall (t: int) :: !(t in store().lost));
init-condition forall (n: Node) :: n.len == 0 && n.log[0] == origin()
  && n.term == 1 && n.role == FOLLOWER && n.copying == 0;
init-condition forall (n: Node) :: n.num == 0 && n.kept == 0 && n.copies == 0
  && n.copyTerm == 0 && (forall (m: tMarker) :: !(m in n.acked));
init-condition forall (c: Chooser) :: c.term == 0 && !c.found
  && (forall (n: machine) :: !(n in c.votes)) && (forall (t: int) :: !(t in c.registry));

// ---------------------------------------------------------------------------
// Words.
// ---------------------------------------------------------------------------

pure registered(m: tMarker): bool = listed(store().markers, m);
// No other marker is registered for its term, so it is or could have been the one.
pure live(m: tMarker): bool = m.term in store().markers ==> store().markers[m.term] == m;
// A log is what its last marker was written on and what came under it since. That marker
// is of the node's or the message's term, or before.
pure ends(log: map[int, tMarker], len: int, t: int): bool =
  0 <= len && 0 <= log[len].since && log[len].since <= len && log[len].term <= t;

// The log holds (m, p), or a copy put a marker of a higher term in it: its rank is at
// least that of (m, p).
pure covers(log: map[int, tMarker], len: int, kept: int, m: tMarker, p: int): bool =
  (0 <= p && p <= len && log[p] == m)
  || (0 <= kept && kept <= len && registered(log[kept]) && log[kept].term > m.term);

// Node n promised t with a rank of at least (m, p), and still has it while it has data.
pure stands(n: Node, t: int, m: tMarker, p: int): bool =
  n.term >= t && (n.hasData ==> covers(n.log, n.len, n.kept, m, p))
  && (!n.hasData && n.copying != 0 ==> t <= n.copyTerm);

// What n acknowledged in term s < t ranks at most (best, at). It is final once n has
// promised t. Once t has a leader that registered, nobody asks.
pure outranks(n: Node, t: int, best: int, at: int, s: int): bool =
  !(t in store().markers) && s in store().markers && s < t && store().markers[s] in n.acked ==>
    s < best || (s == best && n.acked[store().markers[s]] <= at);

// ---------------------------------------------------------------------------

Lemma place {
  invariant one_store: store() is Store && client() is World && first() is Node;
  invariant only_store: forall (s: Store) :: s == store();
}
// The machines a message or a variable names are what they are said to be.
Lemma senders {
  invariant is_promised: forall (e: ePromised) :: sent e ==> e.node is Node;
  invariant is_pull: forall (e: ePull) :: sent e ==> e.node is Node;
  invariant is_copy: forall (e: eCopy) :: sent e ==> e.node is Node;
}
Lemma typed {
  invariant is_name: forall (e: eName) :: sent e ==> e.leader is Node;
  invariant is_register: forall (e: eRegister) :: sent e ==> e.leader is Node;
  invariant is_promise: forall (e: ePromise) :: sent e ==> e.c is Chooser;
  invariant is_leader: forall (t: int) :: t in store().leaders ==> store().leaders[t] is Node;
  invariant is_voter: forall (c: Chooser, n: machine) :: n in c.votes ==> n is Node;
  invariant is_found: forall (c: Chooser) :: c.found ==> c.leader is Node;
}
// Messages reach the machines that handle them.
Lemma config {
  invariant to_store1: forall (e: eRaise) :: sent e ==> e targets store();
  invariant to_store2: forall (e: eChooserReads) :: sent e ==> e targets store() && e.c is Chooser;
  invariant to_store3: forall (e: eNodeReads) :: sent e ==> e targets store() && e.n is Node;
  invariant to_store4: forall (e: eName) :: sent e ==> e targets store();
  invariant to_store5: forall (e: eRegister) :: sent e ==> e targets store();
  invariant to_chooser1: forall (e: eOpenTerm, m: machine) :: sent e && e targets m ==> m is Chooser;
  invariant to_chooser2: forall (e: ePromised, m: machine) :: sent e && e targets m ==> m is Chooser;
  invariant to_chooser3: forall (e: eAsk, m: machine) :: sent e && e targets m ==> m is Chooser && e.n is Node;
  invariant to_chooser4: forall (e: eDecide, m: machine) :: sent e && e targets m ==> m is Chooser;
  invariant to_node1: forall (e: eRecord, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node2: forall (e: eRegistered, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node3: forall (e: ePromise, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node4: forall (e: ePull, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node5: forall (e: eSlice, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node6: forall (e: eCopy, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node7: forall (e: eCopied, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node8: forall (e: ePullNow, m: machine) :: sent e && e targets m ==> m is Node && e.l is Node;
  invariant to_node9: forall (e: eCopyNow, m: machine) :: sent e && e targets m ==> m is Node && e.l is Node;
  invariant to_node10: forall (e: eWrite, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node11: forall (e: eCommit, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node12: forall (e: eRestart, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_client: forall (e: eAcknowledged) :: sent e ==> e targets client();
}

// What never changes. `axiom` is no use for these: UCLID leaves it out of every step.
Lemma unique { invariant drew_once: forall (a: Node, b: Node, m: tMarker) :: drew(a, m) && drew(b, m) ==> a == b; }
Lemma quorums { invariant majorities_meet: forall (a: int, b: int) :: isIn(a, meet(a, b)) && isIn(b, meet(a, b)); }

Lemma name_fits { invariant fits_all: fits_is(); }
Lemma name_joined { invariant joined_all: joined_is(); }
Lemma name_ranks { invariant ranks_all: ranks_is(); }
Lemma name_voted { invariant voted_all: voted_is(); }
Lemma name_held { invariant held_all: held_is(); }
Lemma name_loses { invariant loses_all: loses_is(); }

// The record.
Lemma record {
  invariant origin_is: origin().term == 0 && origin().since == 0 && origin().num == 0;
  invariant store_term: store().term >= 1;
  invariant leader_le: forall (t: int) :: t in store().leaders ==> 1 <= t && t <= store().term;
  invariant marker_le: forall (t: int) :: t in store().markers ==>
    0 <= t && t <= store().term && store().markers[t].term == t;
  invariant first_leader: 1 in store().leaders;
  invariant marker_now: store().term in store().markers ==> store().term in store().leaders;
  invariant marker_0: 0 in store().markers && store().markers[0] == origin();
}
Lemma clock {
  invariant node_term: forall (n: Node) :: 1 <= n.term && n.term <= store().term;
  invariant chooser_term: forall (c: Chooser) :: c.term != 1 && c.term <= store().term;
  invariant name_term: forall (e: eName) :: sent e ==> e.term != 1;
  invariant promise_term: forall (e: ePromise) :: sent e ==> e.term != 1 && e.term <= store().term;
  invariant promised_term: forall (e: ePromised) :: sent e ==> 1 < e.term && e.term <= e.node.term;
}
Lemma terms {
  invariant open_term: forall (e: eOpenTerm) :: sent e ==>
    e.term <= store().term && (!e.named ==> e.term != 1);
  invariant record_term: forall (e: eRecord) :: sent e ==> e.term <= store().term
    && (e.named ==> e.term in store().leaders && store().leaders[e.term] == e.leader);
  invariant pull_term: forall (e: ePull) :: sent e ==> e.term <= e.node.term;
  invariant copy_term: forall (e: eCopy) :: sent e ==> e.term <= e.node.term;
  invariant copied_term: forall (e: eCopied, n: Node) :: sent e && e targets n ==> e.term <= n.term;
  invariant register_term: forall (e: eRegister) :: sent e ==>
    e.marker.term == e.term && e.term <= store().term && e.term in store().leaders;
}

// A leader's last marker is its own term's.
Lemma own {
  invariant registered_is: forall (e: eRegistered) :: sent e ==> registered(e.marker);
  invariant own_term: forall (n: Node) :: n.role != FOLLOWER ==> n.hasData && n.copying == 0
    && n.log[n.len].term == n.term;
  invariant leading_registered: forall (n: Node) :: n.role == LEADING ==> registered(n.log[n.len]);
}

// The same marker at a sequence means the same entries up to it.
Lemma histories {
  invariant past_since: history_since();
  invariant past_self: history_self();
  invariant past_below: history_below();
  invariant past_term: history_term();
  invariant past_run: history_run();
}
// Sequences are not negative.
Lemma placed {
  invariant register_since: forall (e: eRegister) :: sent e ==> 0 <= e.marker.since;
  invariant pull_at: forall (e: ePull) :: sent e ==> 0 <= e.at;
  invariant marker_since: forall (t: int) :: t in store().markers ==> 0 <= store().markers[t].since;
}
Lemma logs {
  invariant log_ends: forall (n: Node) :: ends(n.log, n.len, n.term);
  invariant log_line: forall (n: Node, q: int) :: 0 <= q && q <= n.len ==> n.log[q] == under(n.log[n.len], q);
  invariant slice_ends: forall (e: eSlice) :: sent e ==> ends(e.log, e.last, e.term);
  invariant slice_line: forall (e: eSlice, q: int) :: sent e && 0 <= q && q <= e.last ==>
    e.log[q] == under(e.log[e.last], q);
  invariant promised_ends: forall (e: ePromised) :: sent e ==> ends(e.log, e.len, e.term);
  invariant promised_line: forall (e: ePromised, q: int) :: sent e && 0 <= q && q <= e.len ==>
    e.log[q] == under(e.log[e.len], q);
  invariant copied_ends: forall (e: eCopied) :: sent e ==> ends(e.log, e.len, e.term);
  invariant copied_line: forall (e: eCopied, q: int) :: sent e && 0 <= q && q <= e.len ==>
    e.log[q] == under(e.log[e.len], q);
}
// Any entry's marker, not only the last.
Lemma within {
  invariant bound_log: forall (n: Node, q: int) :: 0 <= q && q <= n.len ==>
    0 <= n.log[q].since && n.log[q].since <= q && n.log[q].term <= n.term;
  invariant bound_len: forall (n: Node) :: 0 <= n.len;
}

// The same, as the later lemmas use it: in parts, because the solver takes all of it too far.
Lemma bounds {
  invariant bound_rise: forall (n: Node, q: int) :: 0 <= q && q <= n.len ==> n.log[q].term <= n.log[n.len].term;
  invariant bound_run: forall (n: Node, q: int) :: 0 <= q && q <= n.len && n.log[n.len].since <= q ==>
    n.log[q] == n.log[n.len];
  invariant bound_copied: forall (e: eCopied, q: int) :: sent e && 0 <= q && q <= e.len
    && e.log[e.len].since <= q ==> e.log[q] == e.log[e.len];
  invariant bound_copied_len: forall (e: eCopied) :: sent e ==> 0 <= e.len;
  invariant bound_slice: forall (e: eSlice) :: sent e ==> e.log[e.last].term <= e.term;
}
Lemma lines {
  invariant line_is: forall (n: Node, p: int) :: 0 <= p && p <= n.len ==> n.log[p] == under(n.log[n.len], p);
  invariant line_below: forall (n: Node, q: int, p: int) :: 0 <= p && p <= q && q <= n.len ==>
    n.log[p] == under(n.log[q], p);
  invariant line_run: forall (n: Node, q: int, p: int) :: 0 <= p && p <= q && q <= n.len && n.log[q].since <= p ==>
    n.log[p] == n.log[q];
  invariant line_leads: forall (n: Node) :: n.role == LEADING ==>
    0 <= n.len && registered(n.log[n.len]) && n.log[n.len].term == n.term;
}

// Nothing is shipped before its term has a marker. So where a node's last marker is of its
// own term, that term has one, or the node is the leader that wrote it.
Lemma shipped {
  invariant slice_shipped: forall (e: eSlice) :: sent e ==> e.term in store().markers;
  invariant copied_from: forall (e: eCopied) :: sent e ==>
    registered(e.log[e.len]) && e.log[e.len].term == e.term;
  invariant last_shipped: forall (n: Node) :: n.log[n.len].term == n.term ==>
    drew(n, n.log[n.len]) || n.term in store().markers;
}

// What a node has acknowledged.
Lemma acks {
  invariant acked_is: forall (n: Node, m: tMarker) :: m in n.acked ==>
    0 <= m.since && m.since <= n.acked[m] && 1 <= m.term && m.term <= n.term && m.term in store().markers;
}
// A marker is new when it is written.
Lemma drawn {
  invariant drawn_num: forall (n: Node) :: 0 <= n.num;
  invariant drew_log: forall (l: Node, n: Node, q: int) :: 0 <= q && q <= n.len && drew(l, n.log[q]) ==>
    n.log[q].num <= l.num;
  invariant drew_slice: forall (l: Node, e: eSlice, q: int) :: sent e && 0 <= q && q <= e.last
    && drew(l, e.log[q]) ==> e.log[q].num <= l.num;
  invariant drew_copied: forall (l: Node, e: eCopied, q: int) :: sent e && 0 <= q && q <= e.len
    && drew(l, e.log[q]) ==> e.log[q].num <= l.num;
  invariant drew_acked: forall (l: Node, n: Node, m: tMarker) :: m in n.acked && drew(l, m) ==>
    m.num <= l.num;
}

// While a node leads, or is about to, its marker is the last it drew, and nothing is longer
// under it than its log. So the sequence it writes next is new.
Lemma longest {
  invariant own_log: forall (l: Node) :: l.role != FOLLOWER ==>
    drew(l, l.log[l.len]) && l.log[l.len].num == l.num;
  invariant longest_log: forall (l: Node, n: Node, q: int) :: drew(l, n.log[q]) && l.role != FOLLOWER
    && 0 <= q && q <= n.len && n.log[q].num == l.num ==> q <= l.len;
  invariant longest_slice: forall (l: Node, e: eSlice, q: int) :: sent e && drew(l, e.log[q])
    && l.role != FOLLOWER && 0 <= q && q <= e.last && e.log[q].num == l.num ==> q <= l.len;
  invariant longest_copied: forall (l: Node, e: eCopied, q: int) :: sent e && drew(l, e.log[q])
    && l.role != FOLLOWER && 0 <= q && q <= e.len && e.log[q].num == l.num ==> q <= l.len;
  invariant longest_acked: forall (l: Node, n: Node, m: tMarker) :: drew(l, m) && l.role != FOLLOWER
    && m.num == l.num && m in n.acked ==> n.acked[m] <= l.len;
}

// What a node acknowledged keeps its rank while the node has data. Copies.
Lemma copies {
  invariant copy_id: forall (n: Node) :: 0 <= n.copying && n.copying <= n.copies && n.copyTerm <= n.term;
  invariant copy_is: forall (e: eCopy) :: sent e ==> 1 <= e.id && e.id <= e.node.copies
    && (e.id == e.node.copying ==> e.term == e.node.copyTerm);
  invariant copied_id: forall (e: eCopied, n: Node) :: sent e && e targets n ==> 1 <= e.id && e.id <= n.copies
    && (e.id == n.copying ==> e.term == n.copyTerm);
  invariant copying_log: forall (n: Node) :: n.copying != 0 && n.hasData ==>
    n.log[n.len].term <= n.copyTerm;
  invariant copying_acked: forall (n: Node, m: tMarker) :: n.copying != 0 && !n.hasData && m in n.acked ==>
    m.term <= n.copyTerm;
  invariant copied_log: forall (e: eCopied, n: Node, q: int) :: sent e && e targets n && e.id == n.copying
    && n.hasData && 0 <= q && q <= n.len && n.log[q] == e.log[e.len] ==> q <= e.len;
  invariant copied_acked: forall (e: eCopied, n: Node) :: sent e && e targets n && e.id == n.copying
    && e.log[e.len] in n.acked ==> n.acked[e.log[e.len]] <= e.len;
}
// What a copy that is waited for would do to its node: it holds what the node has, or a
// registered marker of a higher term.
Lemma swaps {
  invariant copied_last: forall (e: eCopied, n: Node) :: sent e && e targets n && e.id == n.copying ==>
    0 <= e.len && registered(e.log[e.len]) && e.log[e.len].term == n.copyTerm;
  invariant copied_keeps: forall (e: eCopied, n: Node, q: int) :: sent e && e targets n && e.id == n.copying
    && n.hasData && 0 <= q && q <= n.len && live(n.log[q]) ==>
      n.log[q].term <= e.log[e.len].term
      && ((q <= e.len && e.log[q] == n.log[q]) || n.log[q].term < e.log[e.len].term);
}
Lemma ranks {
  invariant acked_kept: forall (n: Node, m: tMarker) :: n.hasData && m in n.acked && live(m) ==>
    covers(n.log, n.len, n.kept, m, n.acked[m]);
}

// What a leader counts was acknowledged in its term.
Lemma commits {
  invariant pull_is: forall (e: ePull) :: sent e && e.marker.term == e.term ==>
    e.marker in e.node.acked && e.at <= e.node.acked[e.marker];
  invariant leader_acked: forall (n: Node) :: n.role == LEADING ==>
    n.log[n.len] in n.acked && n.len <= n.acked[n.log[n.len]];
  invariant reported_is: forall (l: Node, n: machine) :: l.role == LEADING && n in l.reported ==> n is Node;
  invariant reported_acked: forall (l: Node, n: Node) :: l.role == LEADING && n in l.reported
    && l.log[l.len].since <= l.reported[n] ==>
    l.log[l.len] in n.acked && l.reported[n] <= n.acked[l.log[l.len]];
}
Lemma acknowledged {
  invariant committed_is: forall (e: eAcknowledged) :: sent e ==>
    registered(e.marker) && e.marker.term == e.term && 1 <= e.term && e.marker.since <= e.at;
}
Lemma committed {
  invariant committed_node: forall (e: eAcknowledged, n: machine) :: sent e && isIn(e.majority, n) ==> n is Node;
  invariant committed_held: forall (e: eAcknowledged, n: Node) :: sent e && isIn(e.majority, n) ==>
    e.marker in n.acked && e.at <= n.acked[e.marker];
}
Lemma tops {
  invariant committed_top: forall (l: Node, e: eAcknowledged) :: sent e && l.role != FOLLOWER
    && l.log[l.len] == e.marker && isIn(e.majority, meet(e.majority, e.majority)) ==> e.at <= l.len;
}

// Of any majority that promised, one had acknowledged. First, a promise carries all that
// its node acknowledged, or outranks it.
Lemma promised {
  invariant promised_acked: forall (e: ePromised, m: tMarker) :: sent e && m in e.node.acked && live(m)
    && m.term < e.term ==> covers(e.log, e.len, e.kept, m, e.node.acked[m]);
}
// The same, for a term that has no marker yet, and what the rank is read from: terms only
// rise along a log.
Lemma rising {
  invariant promised_rise: forall (e: ePromised, r: int, q: int) :: sent e && 0 <= r && r <= q && q <= e.len ==>
    e.log[r].term <= e.log[q].term;
}
Lemma topped {
  invariant promised_since: forall (e: ePromised, q: int) :: sent e && 0 <= q && q <= e.len ==>
    0 <= e.log[q].since && e.log[q].since <= q;
  invariant promised_top: forall (e: ePromised, r: int) :: sent e && 0 <= r && r <= e.len ==> e.log[r].term <= e.term;
}
Lemma carried {
  invariant promised_carries: forall (e: ePromised, s: int) :: sent e && !(e.term in store().markers)
    && s in store().markers && s < e.term && store().markers[s] in e.node.acked ==>
      (0 <= e.node.acked[store().markers[s]] && e.node.acked[store().markers[s]] <= e.len
        && e.log[e.node.acked[store().markers[s]]] == store().markers[s])
      || (0 <= e.kept && e.kept <= e.len && registered(e.log[e.kept])
        && s < e.log[e.kept].term && e.log[e.kept].term < e.term);
}
Lemma standing {
  invariant promised_stands: forall (e: ePromised, q: int) :: sent e && 0 <= q && q <= e.len
    && live(e.log[q]) && e.log[q].term < e.term ==> stands(e.node, e.term, e.log[q], q);
}

// The markers read for a term are final below it.
Lemma registries {
  invariant open_registry: forall (e: eOpenTerm, t: int) :: sent e && !e.named ==>
    (t in e.registry) == (t in store().markers && t < e.term)
    && (t in e.registry ==> e.registry[t] == store().markers[t]);
  invariant chooser_registry: forall (c: Chooser, t: int) ::
    (t in c.registry) == (t in store().markers && t < c.term)
    && (t in c.registry ==> c.registry[t] == store().markers[t]);
}

// Second, a leader is chosen by a majority, none of which outranks it. The winner has, and
// keeps, the rank it was chosen for.
Lemma chosen {
  invariant chooser_best: forall (c: Chooser) :: c.found ==>
    c.leader is Node && registered(c.best) && c.best.term < c.term && c.best.since <= c.bestAt;
  invariant chooser_stands: forall (c: Chooser) :: c.found ==> stands(c.leader, c.term, c.best, c.bestAt);
}
Lemma named {
  invariant name_best: forall (e: eName) :: sent e ==>
    e.leader is Node && registered(e.best) && e.best.term < e.term && e.best.since <= e.at;
  invariant name_stands: forall (e: eName) :: sent e ==> stands(e.leader, e.term, e.best, e.at);
}
// The term has a leader, chosen after an election, and its marker is not registered.
pure elected(): bool = store().term != 1 && store().term in store().leaders
  && !(store().term in store().markers);
Lemma winners {
  invariant won_best: elected() ==>
    store().leaders[store().term] is Node && registered(store().best) && store().best.term < store().term
    && store().best.since <= store().bestAt;
  invariant won_stands: elected() ==> stands(store().leaders[store().term], store().term, store().best, store().bestAt);
}
// And nobody who chose it has acknowledged more.
Lemma chooser_voters {
  invariant chooser_promised: forall (c: Chooser, n: Node) :: n in c.votes ==> n.term >= c.term && c.found;
  invariant chooser_votes: forall (c: Chooser, n: Node, s: int) :: n in c.votes ==>
    outranks(n, c.term, c.best.term, c.bestAt, s);
}
Lemma name_voters {
  invariant name_promised: forall (e: eName, n: Node) :: sent e && isIn(e.majority, n) ==> n.term >= e.term;
  invariant name_votes: forall (e: eName, n: Node, s: int) :: sent e && isIn(e.majority, n) ==>
    outranks(n, e.term, e.best.term, e.at, s);
}
// What the majority had acknowledged above the winner's rank is nothing, and never will be.
Lemma losses {
  invariant lost_registered: forall (s: int) :: s in store().lost ==> s in store().markers;
  invariant lost_term: forall (s: int, n: Node) :: s in store().lost && isIn(store().lostBy[s], n) ==> n.term > s;
  invariant lost_for_good: forall (s: int, n: Node) :: s in store().lost && isIn(store().lostBy[s], n)
    && store().markers[s] in n.acked ==> n.acked[store().markers[s]] < store().lost[s];
}
Lemma ranked {
  invariant lost_above: forall (s: int) :: elected() && s in store().markers && s < store().term
    && s > store().best.term ==> s in store().lost && store().lost[s] <= store().markers[s].since;
  invariant lost_best: elected() ==>
    store().best.term in store().lost && store().lost[store().best.term] <= store().bestAt + 1;
}

// The two majorities share a node, so what is acknowledged is not lost. The third condition
// is always true, and makes the solver think of that node.
Lemma shared {
  invariant shared_node: forall (e: eAcknowledged) :: sent e && e.term in store().lost
    && isIn(e.majority, meet(e.majority, store().lostBy[e.term])) ==> e.at < store().lost[e.term];
}

// The induction over terms, as one invariant. For each marker o that is or may still be
// registered: all that was written under a registered marker of a lower term is lost, or
// what is not lost is in the log o was written on. Its last entry says so for the rest.
pure inherits(o: tMarker): bool = forall (s: int) ::
  s in store().markers && 1 <= s && s < o.term ==> s in store().lost
    && (store().lost[s] <= store().markers[s].since
        || (store().lost[s] <= o.since && under(o, store().lost[s] - 1) == store().markers[s]));
pure inherited_all(): bool = forall (t: int) :: t in store().markers ==> inherits(store().markers[t]);
// If that holds for the registered markers, it holds for the log of the leader that may
// still write its marker. The rank it was chosen for is in that log, or a copy's is.
pure waiting(n: Node): bool = elected() && n.hasData && n.term == store().term
  && store().leaders[store().term] == n;
pure ready_for(n: Node, s: int): bool = s in store().lost
  && (store().lost[s] <= store().markers[s].since
      || (store().lost[s] <= n.len + 1 && n.log[store().lost[s] - 1] == store().markers[s]));
Lemma won {
  invariant won_since: elected() ==> registered(store().best) && store().best.since <= store().bestAt;
  invariant won_rank: forall (n: Node) :: waiting(n) ==>
    registered(store().best) && store().best.term < n.term && store().best.since <= store().bestAt
    && covers(n.log, n.len, n.kept, store().best, store().bestAt);
}
Lemma ready {
  invariant ready_above: forall (n: Node, s: int) :: waiting(n) && s in store().markers && 1 <= s && s < n.term
    && s > store().best.term ==> ready_for(n, s);
  // inherited_all() stands outside the forall: inside, the solver takes a term to refute it
  // with for each n and s, and does not end.
  invariant ready_at: inherited_all() ==> (forall (n: Node, s: int) :: waiting(n) && s in store().markers
    && 1 <= s && s == store().best.term ==> ready_for(n, s));
  invariant ready_below: inherited_all() ==> (forall (n: Node, s: int) :: waiting(n) && s in store().markers
    && 1 <= s && s < store().best.term ==> ready_for(n, s));
}
// The three in one: all that writing a marker needs to know.
Lemma waits {
  invariant waits_ready: inherited_all() ==> (forall (n: Node, s: int) :: waiting(n) && s in store().markers
    && 1 <= s && s < n.term ==> ready_for(n, s));
}
Lemma choosable {
  invariant asked: forall (e: eRegister) :: sent e && e.term == store().term
    && !(e.term in store().markers) ==> inherits(e.marker);
  invariant inherited: inherited_all();
}

Theorem leader_complete {
  // An acknowledged write is in the log every later leader started from, and so in
  // that leader's log for as long as it leads.
  invariant A1_before: forall (e: eAcknowledged, t: int) :: sent e && t in store().markers
    && e.term < t ==> e.at < store().markers[t].since;
  invariant A1_in_log: forall (e: eAcknowledged, t: int) :: sent e && t in store().markers
    && e.term < t ==> under(store().markers[t], e.at) == e.marker;
}
Theorem safety {
  invariant A1_reached: forall (e: eAcknowledged, n: Node) :: sent e && n.role == LEADING
    && e.term <= n.term ==> e.at <= n.len;
  invariant A1_leading: forall (e: eAcknowledged, n: Node) :: sent e && n.role == LEADING
    && e.term <= n.term && e.at <= n.len ==> n.log[e.at] == e.marker;
  // Two acknowledged writes are in one history: the higher one's log holds the lower.
  invariant A1_one_history: forall (e: eAcknowledged, f: eAcknowledged) :: sent e && sent f && e.at <= f.at ==>
    under(f.marker, e.at) == e.marker;
}

Proof {
  prove place, senders, typed, config, unique, quorums, histories, name_fits, name_joined,
    name_ranks, name_voted, name_held, name_loses, record, clock, terms, own, registries;
  prove placed, logs, within using histories, name_fits, name_joined, place, senders, config,
    record, clock, terms, own;
  prove bounds, lines, rising, topped using histories, own, logs, within;
  prove shipped, acks, drawn, acknowledged, longest, copies, commits, committed using unique,
    name_joined, name_held, place, senders, config, record, clock, terms, own, within, bounds;
  prove swaps, ranks, standing, promised, carried using name_joined, place, senders, record,
    clock, own, within, bounds, shipped, acks, copies;
  prove chosen, named, winners, chooser_voters, name_voters, won, ranked using name_joined,
    name_ranks, name_voted, name_loses, place, senders, record, clock, own, within, rising,
    topped, registries, swaps, standing, carried;
  prove losses using name_loses, place, senders, record, clock, own, named, name_voters;
  prove shared, ready using quorums, record, placed, within, bounds, lines, acknowledged,
    committed, won, ranked, losses;
  prove waits using ready;
  prove choosable, leader_complete using quorums, histories, name_fits, name_loses, place,
    record, own, terms, placed, logs, acknowledged, shared, waits;
  prove tops, safety using quorums, record, own, placed, within, bounds, lines, longest,
    acknowledged, committed, leader_complete;
  prove default using place, senders, typed, config, unique, quorums, histories, name_fits,
    name_joined, name_ranks, name_voted, name_held, name_loses, record, clock, terms, own,
    registries, placed, logs, within, bounds, lines, rising, topped, shipped, acks, drawn,
    acknowledged, longest, copies, commits, committed, swaps, ranks, standing, promised,
    carried, chosen, named, winners, chooser_voters, name_voters, won, ranked, losses, shared,
    ready, waits, choosable, leader_complete, tops, safety;
}

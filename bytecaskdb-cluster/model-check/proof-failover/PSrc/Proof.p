// SPDX-License-Identifier: MIT
// What System.p keeps true. Lemmas first, then the promises (Theorems leader_complete,
// all_below and safety).
//
// Proven, for any number of nodes, terms, writes, choosers, restarts, lost disks, failures of
// an engine, copies, member lists and changes of them, with messages lost, late, in any order
// and delivered more than once. The message eAcknowledged stands for a position that a leader
// knows to be committed, whether a client waits for it or not. For each of them:
//   A1_before, A1_in_log      the entry there is in the log on which every later leader that
//                             registered wrote its marker;
//   A1_shown                  so is everything below it;
//   A1_reached, A1_leading    the entry is in the log of every node that leads in its term or
//                             in a later one, for as long as that node leads;
//   A1_one_history            any two of them are in one history: the log of the one with the
//                             higher sequence has the other.
// > [cluster] "Every later leader has every majority-committed write"
// So every later leader has every acknowledged commit. It also has every other entry that
// is committed as far as any leader knew, and only of such entries may a node show anything:
// those of a client that got Unknown, of a plan that nobody waits for, and of earlier terms.
// The list may change between the commit and the later leader, any number of times.
//
// Not proven:
//   - vacuum and its bound: that no node drops an entry which another one still needs;
//   - reads: that a node shows no more than a committed position which its leader sent it for
//     the log it has, snapshot() and wait();
//   - catch_up(), the confirmation of a term, which any node in the term with data may give,
//     and what is answered to a refused plan;
//   - Unknown, Conflict, TooOld and NotApplied, sessions, and that a plan is applied once;
//   - the steps of a copy: three names, renames and syncs. Here a swap is one step, and
//     offline tail rewind (DB::truncate_after) followed by ingesting the leader's marker
//     produces the same log prefix as a copy (failover/PSrc/World.p checks crashing
//     between truncate_after and ingesting the new marker);
//   - which node a chooser takes among those that it may name: that it can lead, that it is
//     the best of them, or whose turn it is. Here it may be any that ranks at least as high
//     as a majority, and those that rank higher may have promised;
//   - what the operator does: the record lost, no majority with data, the first start;
//   - what add_member, remove_member and hand_over do besides the change of the list: a
//     node may be added here that has no data or lacks entries, and the leader may be
//     removed. Nothing above needs that they are not. Nor does it need that only members
//     are asked and named: here any node may be, and only a majority of the list counts. The
//     same goes for a member without data. It promises nothing here, and does not lead, but
//     anyone may raise a term;
//   - that anything ends: a node is ever chosen, a commit is ever acknowledged. So the second
//     condition for a change, that a majority of the next list holds as much as one of the
//     present list, is not in System.p. It keeps the cluster going, and no invariant needs
//     it. The same goes for every timeout: here a term is raised, and the record read, at
//     any time.
// The failover model checks most of these on small instances, ../proof-outcomes the sessions
// and catch_up() of a single leader.
//
// Assumed. Each init-condition below, and the solver is not asked whether they agree:
//   1. there is one record, and reads and swaps of it are linearizable. The leader it is
//      made with is a node;
//   2. no two nodes draw the same marker (drew). A node does not draw one twice, because it
//      counts them;
//   3. any two majorities share a node, of one list or of two that differ by one node
//      (isIn, ofList, near, meet). Nothing is counted: of n nodes and of n + 1, the smallest
//      majorities have n + 2 together. Of lists further apart nothing is assumed;
//   4. a marker stands for a finite history (under, and the history_ facts);
//   5. the names for a condition on a whole log, map or set (fits, joined, ranks, voted,
//      held, loses) hold only where the condition does;
//   6. failover starts as in *Starting a cluster*: term 1, a leader, no marker, any
//      list, and each node with the log of that leader or without data;
//   7. every other field starts at its default, or the proof does not care how.
// And by the way System.p is written:
//   - one process per node id, and a disk that keeps what was synced or loses all of it;
//   - a restart reads the record and adopts its term in one step, before anything else;
//   - what an engine that failed has left in its file is found by resume() or an open later,
//     on a follower. That nothing of it appears once the node is promoted again is a rule of
//     *Becoming the leader*, step 1, and that a leader does not go on after resume() is
//     another. What it finds goes on from the log that the node has;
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

// No two nodes draw the same id. Two majorities share a node, if their lists are near.
init-condition forall (a: Node, b: Node, m: tMarker) :: drew(a, m) && drew(b, m) ==> a == b;
init-condition forall (a: int, b: int) :: near(ofList(a), ofList(b)) ==>
  isIn(a, meet(a, b)) && isIn(b, meet(a, b));
init-condition forall (a: int) :: near(a, a);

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
pure loses_is(): bool = forall (next: map[int, int], by: map[int, int], over: map[int, int],
    lost: map[int, int], lostBy: map[int, int], lostVer: map[int, int], markers: map[int, tMarker],
    q: int, ver: int, best: int, at: int) ::
  loses(next, by, over, lost, lostBy, lostVer, markers, q, ver, best, at) ==>
    (forall (t: int) :: t in next ==>
      (t in lost && next[t] == lost[t] && by[t] == lostBy[t] && over[t] == lostVer[t])
      || (by[t] == q && over[t] == ver && t in markers && t > best && next[t] == markers[t].since)
      || (by[t] == q && over[t] == ver && t == best && next[t] == at + 1))
    && (forall (t: int) :: t in markers && t > best ==> t in next && next[t] == markers[t].since)
    && (forall (t: int) :: t in lost && t <= best ==> t in next && next[t] <= lost[t])
    && best in next && next[best] <= at + 1;
pure pruned_registry_is(): bool =
  forall (reg: map[int, tMarker], markers: map[int, tMarker], floor: int, t: int) ::
    pruned_registry(reg, markers, floor) ==>
      (t in reg == (t in markers && (t == 0 || t >= floor)))
      && (t in reg ==> reg[t] == markers[t]);
init-condition fits_is() && joined_is() && ranks_is() && voted_is() && held_is() && loses_is()
  && pruned_registry_is();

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

// > [cluster] *Starting a cluster*
// The record has term 1, a leader and no marker. A node has the log of that leader, or no
// data. The first list has version 0 and may be any.
init-condition store().term == 1
  && (forall (t: int) :: t in store().leaders == (t == 1)) && store().leaders[1] == first()
  && (forall (t: int) :: t in store().markers == (t == 0)) && store().markers[0] == origin()
  && store().prunedBefore == 0 && store().floor == 0
  && store().ver == 0 && (forall (t: int) :: !(t in store().lost));
init-condition forall (n: Node) :: n.len == 0 && n.log[0] == origin()
  && n.term == 1 && n.role == FOLLOWER && !n.own && n.copying == 0;
init-condition forall (n: Node) :: n.num == 0 && n.kept == 0 && n.copies == 0
  && n.copyTerm == 0 && (forall (m: tMarker) :: !(m in n.acked));
init-condition forall (c: Chooser) :: c.term == 0 && c.pruned == 0 && !c.found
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
  !(t in store().markers) && 1 <= s && s in store().markers && s < t && store().markers[s] in n.acked ==>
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
  invariant is_change: forall (e: eChange) :: sent e ==> e.leader is Node;
  invariant is_prune: forall (e: ePrune) :: sent e ==> e.leader is Node;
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
  invariant to_store6: forall (e: eChange) :: sent e ==> e targets store();
  invariant to_store7: forall (e: ePrune) :: sent e ==> e targets store();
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
  invariant to_node13: forall (e: eChangeNow, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node14: forall (e: eResume, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_node15: forall (e: ePruneNow, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_client: forall (e: eAcknowledged) :: sent e ==> e targets client();
}

// What never changes. `axiom` is no use for these: UCLID leaves it out of every step.
Lemma unique { invariant drew_once: forall (a: Node, b: Node, m: tMarker) :: drew(a, m) && drew(b, m) ==> a == b; }
Lemma quorums {
  invariant majorities_meet: forall (a: int, b: int) :: near(ofList(a), ofList(b)) ==>
    isIn(a, meet(a, b)) && isIn(b, meet(a, b));
  invariant near_self: forall (a: int) :: near(a, a);
}

Lemma name_fits { invariant fits_all: fits_is(); }
Lemma name_joined { invariant joined_all: joined_is(); }
Lemma name_ranks { invariant ranks_all: ranks_is(); }
Lemma name_voted { invariant voted_all: voted_is(); }
Lemma name_held { invariant held_all: held_is(); }
Lemma name_loses { invariant loses_all: loses_is(); }
Lemma name_pruned_registry { invariant pruned_registry_all: pruned_registry_is(); }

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
  invariant pruned_le: 0 <= store().prunedBefore && store().prunedBefore <= store().term
    && (store().prunedBefore > 0 ==> store().prunedBefore in store().markers);
  invariant floor_le: 0 <= store().floor && store().floor <= store().prunedBefore;
}
Lemma clock {
  invariant node_term: forall (n: Node) :: 1 <= n.term && n.term <= store().term;
  invariant asked_term: forall (n: Node) :: n.copyTerm <= n.term;
  invariant chooser_term: forall (c: Chooser) :: c.term != 1 && c.term <= store().term;
  invariant name_term: forall (e: eName) :: sent e ==> e.term != 1 && e.term <= store().term;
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
  invariant bound_slice: forall (e: eSlice, q: int) :: sent e && 0 <= q && q <= e.last ==>
    e.log[q].term <= e.term;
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

// While the log of a node ends under a marker that it wrote, that is the last it drew, and
// nothing is longer under it than its log. So the sequence it writes next, or that resume()
// finds, is new. It is so while the node leads, or is about to.
Lemma longest {
  invariant own_leads: forall (l: Node) :: l.role != FOLLOWER ==> l.own;
  invariant own_log: forall (l: Node) :: l.own ==>
    drew(l, l.log[l.len]) && l.log[l.len].num == l.num;
  invariant longest_log: forall (l: Node, n: Node, q: int) :: drew(l, n.log[q]) && l.own
    && 0 <= q && q <= n.len && n.log[q].num == l.num ==> q <= l.len;
  invariant longest_slice: forall (l: Node, e: eSlice, q: int) :: sent e && drew(l, e.log[q])
    && l.own && 0 <= q && q <= e.last && e.log[q].num == l.num ==> q <= l.len;
  invariant longest_copied: forall (l: Node, e: eCopied, q: int) :: sent e && drew(l, e.log[q])
    && l.own && 0 <= q && q <= e.len && e.log[q].num == l.num ==> q <= l.len;
  invariant longest_acked: forall (l: Node, n: Node, m: tMarker) :: drew(l, m) && l.own
    && m.num == l.num && m in n.acked ==> n.acked[m] <= l.len;
}

// What a node acknowledged keeps its rank while the node has data. Copies.
Lemma copies {
  invariant copy_id: forall (n: Node) :: 0 <= n.copying && n.copying <= n.copies;
  invariant copy_is: forall (e: eCopy) :: sent e ==> 1 <= e.id && e.id <= e.node.copies
    && (e.id == e.node.copying ==> e.term == e.node.copyTerm);
  invariant copied_id: forall (e: eCopied, n: Node) :: sent e && e targets n ==> 1 <= e.id && e.id <= n.copies
    && (e.id == n.copying ==> e.term == n.copyTerm);
  invariant copying_log: forall (n: Node) :: n.copying != 0 && n.hasData ==>
    n.log[n.len].term <= n.copyTerm;
  invariant copying_acked: forall (n: Node, m: tMarker) :: n.copying != 0 && !n.hasData && m in n.acked ==>
    m.term <= n.copyTerm;
  // It is not under a marker of the node's own: a node that leads has given up its copies.
  invariant copied_other: forall (e: eCopied, n: Node) :: sent e && e targets n && e.id == n.copying ==>
    !drew(n, e.log[e.len]);
  // What an ingest() that threw has left: any copy in progress was begun after it.
  invariant thrown_id: forall (e: eSlice, n: Node) :: sent e && e targets n && e.thrown != 0 ==>
    1 <= e.thrown && e.thrown <= n.copies + 1 && (n.copying == 0 || e.thrown <= n.copying);
  invariant thrown_term: forall (e: eSlice, n: Node) :: sent e && e targets n && e.thrown != 0 ==>
    e.term <= n.term && (n.copying == 0 || e.term <= n.copyTerm);
  invariant thrown_copied: forall (e: eSlice, c: eCopied, n: Node, q: int) :: sent e && sent c && e targets n
    && c targets n && e.thrown != 0 && c.id == n.copying && 0 <= q && q <= e.last
    && e.log[q] == c.log[c.len] ==> q <= c.len;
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
  invariant pull_is: forall (e: ePull) :: sent e && e.marker.term == e.term && !drew(e.node, e.marker) ==>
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

// The member lists. Each version is one node away from the one before.
Lemma versions {
  invariant ver_low: 0 <= store().ver;
  invariant near_next: forall (j: int, k: int) :: 0 <= j && j <= k && k <= j + 1 && k <= store().ver ==>
    near(store().lists[j], store().lists[k]);
  invariant change_list: forall (e: eChange) :: sent e ==> 0 <= e.ver && e.ver <= store().ver
    && near(store().lists[e.ver], e.wanted) && ofList(e.majority) == store().lists[e.ver];
  invariant prune_list: forall (e: ePrune) :: sent e ==> 0 <= e.ver && e.ver <= store().ver
    && ofList(e.majority) == store().lists[e.ver];
  invariant pruned_ver: store().prunedBefore > 0 ==> 0 <= store().pruneVer
    && store().pruneVer <= store().ver && ofList(store().pruneBy) == store().lists[store().pruneVer];
  invariant registered_list: forall (e: eRegistered) :: sent e ==> 0 <= e.ver && e.ver <= store().ver
    && e.members == store().lists[e.ver];
  invariant record_list: forall (e: eRecord) :: sent e ==> 0 <= e.ver && e.ver <= store().ver
    && e.members == store().lists[e.ver];
  invariant leads_list: forall (n: Node) :: n.role == LEADING ==> 0 <= n.ver && n.ver <= store().ver
    && n.members == store().lists[n.ver];
  invariant acknowledged_list: forall (e: eAcknowledged) :: sent e ==> 0 <= e.ver && e.ver <= store().ver
    && ofList(e.majority) == store().lists[e.ver];
  invariant base_list: forall (k: int) :: 1 <= k && k <= store().ver ==>
    ofList(store().baseBy[k]) == store().lists[k - 1];
}
// The present term, while it may still get a leader: its list does not change.
pure unled(t: int): bool = t == store().term && !(t in store().markers);
Lemma choosers_lists {
  invariant open_list: forall (e: eOpenTerm) :: sent e && !e.named && unled(e.term) ==>
    e.members == store().lists[store().ver];
  invariant chooser_list: forall (c: Chooser) :: unled(c.term) ==> c.members == store().lists[store().ver];
  invariant name_list: forall (e: eName) :: sent e && unled(e.term) ==>
    ofList(e.majority) == store().lists[store().ver];
}
// What let a change or prune through is in its leader's term, and is held like a commit.
Lemma changes {
  invariant change_is: forall (e: eChange) :: sent e ==>
    registered(e.marker) && e.marker.term == e.term && 1 <= e.term && e.marker.since <= e.at;
  invariant prune_is: forall (e: ePrune) :: sent e ==>
    registered(e.marker) && e.marker.term == e.term && 1 <= e.term && e.marker.since <= e.at;
  invariant base_is: forall (k: int) :: 1 <= k && k <= store().ver ==>
    1 <= store().baseTerm[k] && store().baseTerm[k] in store().markers;
  invariant base_after_prune: forall (k: int) :: store().prunedBefore > 0
    && store().pruneVer < k && k <= store().ver ==> store().prunedBefore <= store().baseTerm[k];
}
Lemma grounds {
  invariant change_node: forall (e: eChange, n: machine) :: sent e && isIn(e.majority, n) ==> n is Node;
  invariant change_held: forall (e: eChange, n: Node) :: sent e && isIn(e.majority, n) ==>
    e.marker in n.acked && e.at <= n.acked[e.marker];
  invariant prune_node: forall (e: ePrune, n: machine) :: sent e && isIn(e.majority, n) ==> n is Node;
  invariant prune_held: forall (e: ePrune, n: Node) :: sent e && isIn(e.majority, n) ==>
    e.marker in n.acked && e.at <= n.acked[e.marker];
  invariant pruned_node: forall (n: machine) :: store().prunedBefore > 0
    && isIn(store().pruneBy, n) ==> n is Node;
  invariant base_node: forall (k: int, n: machine) :: 1 <= k && k <= store().ver
    && isIn(store().baseBy[k], n) ==> n is Node;
}
Lemma held_on {
  invariant base_held: forall (k: int, n: Node) :: 1 <= k && k <= store().ver
    && isIn(store().baseBy[k], n) ==> store().markers[store().baseTerm[k]] in n.acked
      && store().baseAt[k] <= n.acked[store().markers[store().baseTerm[k]]];
  invariant pruned_held: forall (n: Node) :: store().prunedBefore > 0
    && isIn(store().pruneBy, n) ==> store().markers[store().prunedBefore] in n.acked
      && store().pruneAt <= n.acked[store().markers[store().prunedBefore]];
}
// A leader that is not leading yet has asked for no change and acknowledged nothing.
Lemma fresh {
  invariant drew_register: forall (l: Node, e: eRegister) :: sent e && drew(l, e.marker) ==>
    e.marker.num <= l.num;
  invariant drew_marker: forall (l: Node, t: int) :: t in store().markers && drew(l, store().markers[t]) ==>
    store().markers[t].num <= l.num;
  invariant fresh_change: forall (n: Node, e: eChange) :: sent e && n.role == PROMOTING ==>
    e.marker != n.log[n.len];
  invariant fresh_acknowledged: forall (n: Node, e: eAcknowledged) :: sent e && n.role == PROMOTING ==>
    e.marker != n.log[n.len];
}
// A leader goes on from the version of its last change, and past all it has acknowledged.
Lemma leads {
  invariant leads_change: forall (l: Node, e: eChange) :: sent e && l.role == LEADING
    && e.marker == l.log[l.len] ==> e.ver <= l.ver;
  invariant leads_acknowledged: forall (l: Node, e: eAcknowledged) :: sent e && l.role == LEADING
    && e.marker == l.log[l.len] ==> e.at <= l.committedAt && e.ver <= l.ver;
}
Lemma waited {
  invariant change_waited: forall (c: eChange, e: eAcknowledged) :: sent c && sent e
    && c.marker == e.marker && e.ver < c.ver ==> e.at <= c.at;
}
// A leader's list is the record's or the one before, until a later term changes the list.
Lemma behind {
  invariant registered_behind: forall (n: Node, e: eRegistered, k: int) :: sent e && n.role == PROMOTING
    && e.marker == n.log[n.len] && e.ver + 1 <= k && k <= store().ver ==> e.marker.term < store().baseTerm[k];
  invariant leads_behind: forall (l: Node, k: int) :: l.role == LEADING
    && l.ver + 2 <= k && k <= store().ver ==> l.term < store().baseTerm[k];
}
// What was acknowledged under one version is covered by the second change after it, and by
// every later one.
Lemma covered {
  invariant acknowledged_covered: forall (e: eAcknowledged, k: int) :: sent e
    && e.ver + 2 <= k && k <= store().ver ==> e.term < store().baseTerm[k]
      || (e.term == store().baseTerm[k] && e.at <= store().baseAt[k]);
}
// The election that says what of a term is lost was held after its leader's last list.
Lemma lost_versions {
  invariant lost_below: forall (s: int) :: s in store().lost ==> s < store().term;
  invariant lost_list: forall (s: int) :: s in store().lost ==> 0 <= store().lostVer[s]
    && store().lostVer[s] <= store().ver && ofList(store().lostBy[s]) == store().lists[store().lostVer[s]];
  invariant lost_registered_ver: forall (e: eRegistered) :: sent e && e.marker.term in store().lost ==>
    e.ver <= store().lostVer[e.marker.term];
  invariant lost_record_ver: forall (e: eRecord) :: sent e && e.term in store().lost ==>
    e.ver <= store().lostVer[e.term];
  invariant lost_leads_ver: forall (l: Node) :: l.role == LEADING && l.term in store().lost ==>
    l.ver <= store().lostVer[l.term];
  invariant lost_acknowledged_ver: forall (e: eAcknowledged) :: sent e && e.term in store().lost ==>
    e.ver <= store().lostVer[e.term];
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

// The live markers read for a term are final below it (terms >= pruned).
Lemma registries {
  invariant open_registry: forall (e: eOpenTerm, t: int) :: sent e && !e.named ==>
    (t in e.registry) == (t in store().markers && t < e.term && (t == 0 || t >= e.pruned))
    && (t in e.registry ==> e.registry[t] == store().markers[t])
    && 0 <= e.pruned && e.pruned <= store().floor && e.pruned < e.term;
  invariant chooser_registry: forall (c: Chooser, t: int) ::
    (t in c.registry) == (t in store().markers && t < c.term && (t == 0 || t >= c.pruned))
    && (t in c.registry ==> c.registry[t] == store().markers[t])
    && 0 <= c.pruned && c.pruned <= store().floor && (c.term > 0 ==> c.pruned < c.term);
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
// And nobody who chose it has acknowledged more above c.pruned; once a majority votes
// for the open term, it meets pruneBy (or baseBy with baseTerm >= prunedBefore), forcing
// best.term >= prunedBefore and making outranks hold for every term s (including pruned
// terms < e.pruned).
Lemma chooser_voters {
  invariant chooser_promised: forall (c: Chooser, n: Node) :: n in c.votes ==> n.term >= c.term && c.found;
  invariant chooser_votes: forall (c: Chooser, n: Node, s: int) :: n in c.votes
    && c.pruned <= s ==> outranks(n, c.term, c.best.term, c.bestAt, s);
}
Lemma name_voters {
  invariant name_pruned_le: forall (e: eName) :: sent e ==>
    0 <= e.pruned && e.pruned <= store().floor && e.pruned < e.term;
  invariant name_promised: forall (e: eName, n: Node) :: sent e && isIn(e.majority, n) ==> n.term >= e.term;
  invariant name_votes_above: forall (e: eName, n: Node, s: int) :: sent e && isIn(e.majority, n)
    && e.pruned <= s ==> outranks(n, e.term, e.best.term, e.at, s);
}
Lemma prune_over_shared {
  invariant prune_shared_same: forall (e: eName) :: sent e && unled(e.term)
    && store().prunedBefore > 0 && store().pruneVer == store().ver
    && isIn(store().pruneBy, meet(store().pruneBy, e.majority))
    && isIn(e.majority, meet(store().pruneBy, e.majority)) ==>
    store().prunedBefore <= e.best.term;
  invariant prune_shared_later: forall (e: eName) :: sent e && unled(e.term)
    && store().prunedBefore > 0 && store().pruneVer < store().ver
    && isIn(store().baseBy[store().ver], meet(store().baseBy[store().ver], e.majority))
    && isIn(e.majority, meet(store().baseBy[store().ver], e.majority)) ==>
    store().prunedBefore <= e.best.term;
}
Lemma prune_over {
  invariant name_above_pruned: forall (e: eName) :: sent e && unled(e.term)
    && store().prunedBefore > 0 ==> store().prunedBefore <= e.best.term;
}
Lemma name_all_votes {
  invariant name_votes: forall (e: eName, n: Node, s: int) :: sent e && unled(e.term)
    && isIn(e.majority, n) ==> outranks(n, e.term, e.best.term, e.at, s);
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

// The best report ranks at least as high as what let the last change through: that was
// held by a majority of the list before the present one.
pure topped_by(k: int, best: int, at: int): bool =
  store().baseTerm[k] < best || (store().baseTerm[k] == best && store().baseAt[k] <= at);
Lemma over_shared {
  invariant name_shared: forall (e: eName) :: sent e && unled(e.term) && 1 <= store().ver
    && isIn(store().baseBy[store().ver], meet(store().baseBy[store().ver], e.majority))
    && isIn(e.majority, meet(store().baseBy[store().ver], e.majority)) ==>
    topped_by(store().ver, e.best.term, e.at);
}
Lemma over {
  invariant name_over: forall (e: eName) :: sent e && unled(e.term) && 1 <= store().ver ==>
    topped_by(store().ver, e.best.term, e.at);
}
Lemma lost_over {
  // With k and not lostVer[s] inside: the solver gets lost in terms it can nest.
  invariant lost_base: forall (s: int, k: int) :: s in store().lost && 1 <= k && k == store().lostVer[s] ==>
    store().baseTerm[k] < s || (store().baseTerm[k] == s && store().baseAt[k] < store().lost[s]);
}

// So what is acknowledged is not lost. Counted on the list that the election was held on or
// on the one before: the two majorities share a node. Counted on an older one: what let the
// last change through covers it. The conditions on meet(), here and in name_shared, and the
// one on baseTerm follow from the lemmas above; they are written out to make the solver
// think of that node and of that change.
Lemma shared_near {
  invariant shared_one: forall (e: eAcknowledged) :: sent e && e.term in store().lost
    && isIn(e.majority, meet(e.majority, store().lostBy[e.term]))
    && isIn(store().lostBy[e.term], meet(e.majority, store().lostBy[e.term])) ==>
    e.at < store().lost[e.term];
}
Lemma shared_far {
  invariant shared_older: forall (e: eAcknowledged) :: sent e && e.term in store().lost
    && e.ver + 2 <= store().lostVer[e.term] && 1 <= store().baseTerm[store().lostVer[e.term]] ==>
    e.at < store().lost[e.term];
}
Lemma shared {
  invariant shared_node: forall (e: eAcknowledged) :: sent e && e.term in store().lost ==>
    e.at < store().lost[e.term];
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
Theorem all_below {
  // So is everything below it, whoever wrote it and whatever its client was told.
  invariant A1_shown: forall (e: eAcknowledged, t: int, q: int) :: sent e && t in store().markers
    && e.term < t && 0 <= q && q <= e.at ==> under(store().markers[t], q) == under(e.marker, q);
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
    name_ranks, name_voted, name_held, name_loses, name_pruned_registry, record, clock, terms, own, registries;
  prove placed, logs, within using histories, name_fits, name_joined, place, senders, config,
    record, clock, terms, own;
  prove bounds, lines, rising, topped using histories, own, logs, within;
  prove versions, choosers_lists using quorums, place, senders, config, record, clock, terms, own;
  prove shipped, acks, drawn, acknowledged, longest, copies, commits, committed using unique,
    name_joined, name_held, place, senders, config, record, clock, terms, own, within, bounds;
  prove changes, grounds using unique, name_held, place, senders, config, record, clock, terms, own,
    within, bounds, versions, longest, acks, commits;
  prove held_on, fresh, leads, waited using unique, place, senders, config, record, clock, terms,
    own, within, bounds, versions, drawn, acknowledged, longest, changes, grounds;
  prove behind, covered, swaps, ranks, standing, promised, carried using name_joined, place,
    senders, record, clock, own, within, bounds, versions, shipped, acks, acknowledged, copies,
    changes, fresh, leads, waited;
  prove chosen, named, winners, chooser_voters, name_voters, won, ranked using name_joined,
    name_ranks, name_voted, name_loses, name_pruned_registry, place, senders, record, clock, own,
    within, rising, topped, registries, swaps, standing, carried;
  prove prune_over_shared using place, record, versions, choosers_lists, changes, grounds, held_on,
    name_voters;
  prove prune_over using quorums, place, record, versions, choosers_lists, prune_over_shared;
  prove name_all_votes using place, record, name_voters, prune_over;
  prove losses using name_loses, place, senders, record, clock, own, acks, named, name_voters,
    name_all_votes;
  prove lost_versions, over_shared using name_loses, place, senders, record, clock, own,
    versions, choosers_lists, changes, grounds, held_on, named, name_all_votes;
  prove over, shared_near, ready using place, quorums, record, placed, within, bounds, lines,
    versions, choosers_lists, acknowledged, committed, won, ranked, losses, over_shared;
  prove lost_over using name_loses, place, record, versions, changes, lost_versions, over;
  prove waits using ready;
  prove shared_far using place, versions, covered, lost_versions, lost_over;
  prove shared using quorums, versions, changes, lost_versions, shared_near, shared_far;
  prove choosable, leader_complete using quorums, histories, name_fits, name_loses, place,
    record, own, terms, placed, logs, acknowledged, shared, waits;
  prove all_below using histories, placed, acknowledged, leader_complete;
  prove tops, safety using quorums, record, own, placed, within, bounds, lines, longest,
    acknowledged, committed, leader_complete;
  prove default using place, senders, typed, config, unique, quorums, histories, name_fits,
    name_joined, name_ranks, name_voted, name_held, name_loses, name_pruned_registry, record, clock,
    terms, own, registries, placed, logs, within, bounds, lines, rising, topped, versions,
    choosers_lists, shipped, acks, drawn, acknowledged, longest, copies, commits, committed, changes,
    grounds, held_on, fresh, leads, waited, behind, covered, swaps, ranks, standing, promised,
    carried, chosen, named, winners, chooser_voters, name_voters, prune_over_shared, prune_over,
    name_all_votes, won, ranked, losses, lost_versions, over_shared, over, lost_over,
    shared_near, shared_far, shared, ready, waits, choosable, leader_complete,
    all_below, tops, safety;
}

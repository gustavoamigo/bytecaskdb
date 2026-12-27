// SPDX-License-Identifier: MIT
// What System.p keeps true. Lemmas first, then the promises (Theorem safety).
//
// Proven, for any number of nodes, sessions, requests, catch_up() calls and restarts, with
// messages lost, late and in any order:
//   P1  a request answered NotApplied, Conflict or TooOld is never applied;
//   P2  no request is given to apply_batch twice;
//   P3  a request answered Committed is applied;
//   P4  once an OPEN is answered, nothing of an earlier session is applied any more;
//   P5  once a SETTLE is answered in an open session, nor is that request. Both but for a
//       write whose apply_batch threw, which resume() may bring back;
//   P6  after an Unknown, a catch_up() called after it is conclusive. The node's side is
//       proven too: its list of requests, and that it settles them before it asks.
//       It is a fact about the position, from the moment the leader has answered and for
//       good. So it is the same whether the node reaches it in the call, or in a wait()
//       after the call ran out of time and gave the position to its caller, whatever has
//       restarted in between. It is about the requests that had returned Unknown when
//       catch_up() was called, and no later one;
//   P7  while a commit() is running, its SETTLE is Unknown only if apply_batch threw or
//       the leader restarted.
// All of it holds while the leader forgets what is below its bound, the highest of the
// lowest numbers it has received in the session. A request whose commit() has returned
// Unknown does not hold the bound down: the SETTLE of a catch_up() may be Unknown where
// the leader once knew, and P6 needs an answer, not the outcome.
//
// Assumed, by the way System.p is written:
//   - one process per node id: a restart ends the old one before the new one starts;
//   - a plan is sent once, and a message is delivered at most once;
//   - a number is taken and its plan sent in one step. A node that does it in two has to
//     count the number as running from the moment it is taken;
//   - a step of the leader, or of a node, is not interrupted: apply_batch, taking the
//     position and waiting are steps of their own, the rest of a handler is one;
//   - there is one leader and one log.
//
// Not proven:
//   - that anything ends: a commit(), a catch_up(), or that the lowest number ever rises.
//     So nothing is said about how much the leader remembers, only that it may forget;
//   - two processes under one node id, a plan that is sent again or delivered twice;
//   - a replaced leader, a node that does not lead and answers, a fork;
//   - that the node waits for `at`, in catch_up() or in wait(), and that a read there
//     shows what the log has up to it;
//   - that catch_up() leaves a running commit() alone ("and no other"). Here any request
//     in use may be settled at any time, and P1 to P7 hold;
//   - commits made on the leader itself, and what the guards of a plan decide.
// The outcomes model checks some of these on small instances, ../following the replacement
// of a leader and the reads.
//
// Second line of defence: rules without which the proof still closes. That was checked by
// hand; run.py does not repeat it. Nothing changes without these:
//   - a plan whose number is running is refused: it guards against a transport that
//     delivers twice, or a node that sends twice;
//   - a degraded leader does not call apply_batch: it only spares an Unknown;
//   - the question is refused in a session that is not open: a node settles its list
//     first, and only a later process of it ends a session in use. Without this rule
//     the proof needs stronger lemmas than the ones below.
// Without this one an answer changes that no caller gets. It has a mutant:
//   - a SETTLE in a session the leader knows it has ended is Unknown. A process that has
//     stopped may otherwise be told NotApplied of a write that is applied, P1.
//
// Read it with run.py's unsound_uses(): `using` assumes a lemma after the step as well
// as before it, so each line of the Proof names only what is proven above it.

// The configuration: one leader, any number of nodes.
init-condition leader() is Leader;
init-condition forall (l: Leader) :: l == leader();

// Every field starts at its default.
init-condition forall (n: Node) :: !n.isOpening && !n.hasSession && n.session == 0 && n.num == 0
  && n.names == 0 && n.attempt == 0 && n.since == 0 && n.ready == default(set[int])
  && n.mine == default(set[tReq])
  && n.waiting == default(set[tReq]) && n.unsure == default(set[tReq]) && n.returned == default(set[tReq]);
init-condition leader().log == default(map[tReq, int]) && leader().tip == 0
  && leader().undecided == default(set[tReq]);
init-condition leader().latest == default(map[Node, int]) && leader().unanswered == default(set[tSession])
  && leader().running == default(set[tReq]) && leader().outcomes == default(map[tReq, tOutcome])
  && leader().closed == default(set[tReq]) && leader().lowest == default(map[Node, int]);
init-condition leader().opened == default(set[tSession]) && leader().ever == default(set[tSession])
  && leader().told == default(set[tSession]) && leader().given == default(set[tReq])
  && leader().twice == default(set[tReq]) && leader().settled == default(set[tReq])
  && leader().threw == default(set[tReq]) && leader().left == default(set[tReq]);

// The leader has the session open.
pure open(s: tSession): bool = s.node in leader().latest && leader().latest[s.node] == s.session;
pure active(q: tReq): bool = open((node=q.node, session=q.session));
// The leader refuses its number for being below the lowest one it has heard.
pure below(q: tReq): bool = active(q) && q.num < leader().lowest[q.node];

// A session the leader has lost, for one a node had an answer for: it restarted since.
pure lost(s: tSession): bool = !(s in leader().opened);
// Or the node did.
pure prior(s: tSession): bool = s.session <= s.node.since;

// Why a SETTLE may be Unknown: apply_batch threw, the leader has restarted, or the
// commit() is over, with its outcome, with Unknown or with the process.
pure excused(q: tReq): bool = q in leader().threw || lost((node=q.node, session=q.session))
  || !(q in q.node.waiting);

Lemma config {
  invariant one_leader: leader() is Leader;
  invariant only_leader: forall (l: Leader) :: l == leader();
  invariant to_l1: forall (e: eOpen) :: sent e ==> e targets leader() && e.s.node is Node;
  invariant to_l2: forall (e: ePlan) :: sent e ==> e targets leader() && e.q.node is Node;
  invariant to_l3: forall (e: eSettle) :: sent e ==> e targets leader() && e.q.node is Node;
  invariant to_l4: forall (e: eGot) :: sent e ==> e targets leader() && e.q.node is Node;
  invariant to_l5: forall (e: ePosition) :: sent e ==> e targets leader() && e.s.node is Node;
  invariant to_l6: forall (e: eEnd) :: sent e ==> e targets leader();
  invariant to_l7: forall (e: eAnswerOpen) :: sent e ==> e targets leader();
  invariant to_l8: forall (e: eResume) :: sent e ==> e targets leader();
  invariant to_l9: forall (e: eRestart) :: sent e ==> e targets leader();
  invariant to_l10: forall (e: eTakePosition) :: sent e ==> e targets leader() && e.s.node is Node;
  invariant to_l11: forall (e: eLowest) :: sent e ==> e targets leader() && e.s.node is Node;
  invariant to_n1: forall (e: eOpened) :: sent e ==> e targets e.s.node && e.s.node is Node;
  invariant to_n2: forall (e: eReply) :: sent e ==> e targets e.q.node && e.q.node is Node;
  invariant to_n3: forall (e: eSettled) :: sent e ==> e targets e.q.node && e.q.node is Node;
  invariant to_n4: forall (e: ePositionIs) :: sent e ==> e targets e.s.node && e.s.node is Node;
  invariant to_n5: forall (e: eStartOpen, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_n6: forall (e: eStartCommit, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_n7: forall (e: eStartSettle, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_n8: forall (e: eStartCatchUp, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_n9: forall (e: eNodeRestart, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_n10: forall (e: eOpenRefused) :: sent e ==> e targets e.s.node && e.s.node is Node;
  invariant to_n11: forall (e: ePositionRefused) :: sent e ==> e targets e.s.node && e.s.node is Node;
  invariant to_n12: forall (e: eGiveUp, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_n13: forall (e: eStartLowest, m: machine) :: sent e && e targets m ==> m is Node;
  invariant to_n14: forall (e: eCatchUp) :: sent e ==> e targets e.node && e.node is Node;
  invariant unanswered_node: forall (s: tSession) :: s in leader().unanswered ==> s.node is Node;
  invariant running_node: forall (q: tReq) :: q in leader().running ==> q.node is Node;
  invariant mine_node: forall (n: Node, q: tReq) :: q in n.mine ==> q.node == n;
  invariant waiting_mine: forall (n: Node, q: tReq) :: q in n.waiting ==> q in n.mine;
  invariant unsure_mine: forall (n: Node, q: tReq) :: q in n.unsure ==> q in n.mine && q in n.returned;
  invariant returned_mine: forall (n: Node, q: tReq) :: q in n.returned ==> q in n.mine;
}

// Sessions, on both sides, and what a node sends.
Lemma sessions {
  invariant opening: forall (n: Node) :: n.isOpening ==> !n.hasSession;
  invariant open_le: forall (e: eOpen) :: sent e ==> e.s.session <= e.s.node.attempt;
  invariant open_once: forall (e1: eOpen, e2: eOpen) :: sent e1 && sent e2 && e1.s == e2.s ==> e1 == e2;
  invariant session_ready: forall (n: Node) :: n.hasSession ==> n.session in n.ready;
  invariant mine_ready: forall (n: Node, q: tReq) :: q in n.mine ==> q.session in n.ready;
  invariant mine_num: forall (n: Node, q: tReq) ::
    q in n.mine && n.hasSession && q.session == n.session ==> q.num < n.num;
  invariant plan_mine: forall (e: ePlan) :: sent e ==> e.q in e.q.node.mine;
  invariant plan_once: forall (e1: ePlan, e2: ePlan) :: sent e1 && sent e2 && e1.q == e2.q ==> e1 == e2;
  invariant settle_mine: forall (e: eSettle) :: sent e ==> e.q in e.q.node.mine;
  invariant answer_mine: forall (r: eSettled) :: sent r ==> r.q in r.q.node.mine;
  invariant position_ready: forall (e: ePosition) :: sent e ==> e.s.session in e.s.node.ready;

  // A session is opened once, and one a node has used stays ended once another is opened.
  invariant ever_node: forall (s: tSession) :: s in leader().ever ==>
    s.node is Node && s.session <= s.node.attempt;
  invariant ever_received: forall (e: eOpen) :: sent e && e.s in leader().ever ==> !inflight e;
  invariant latest_ever: forall (s: tSession) :: open(s) ==> s in leader().ever;
  invariant opened_ever: forall (s: tSession) :: s in leader().opened ==> s in leader().ever;
  invariant unanswered_ever: forall (s: tSession) :: s in leader().unanswered ==> s in leader().ever;
  invariant told_ever: forall (s: tSession) :: s in leader().told ==> s in leader().ever;
  invariant answer_told: forall (e: eOpened) :: sent e ==> e.s in leader().told;
  invariant ready_told: forall (n: Node, i: int) :: i in n.ready ==> (node=n, session=i) in leader().told;
  invariant ready_past: forall (n: Node, i: int) :: i in n.ready && n.isOpening ==> i < n.attempt;
  invariant superseded: forall (s: tSession, o: tSession) :: s in leader().ever && o.node == s.node
    && o.session < s.session && o.session in o.node.ready ==> !open(o);
}

// Only a restart of the leader ends the session a node uses. An OPEN never names a session
// its node may still use: one the leader has open, that the node was told is open and has
// not been told is refused.
Lemma in_use {
  invariant since_le: forall (n: Node) :: n.since <= n.attempt && (n.isOpening ==> n.since < n.attempt);
  invariant names_le: forall (n: Node) :: n.names <= n.attempt;
  invariant attempt_ge: forall (n: Node) :: 0 <= n.attempt;
  invariant names_past: forall (n: Node) :: n.isOpening ==> n.names < n.attempt;
  invariant open_names_past: forall (e: eOpen) :: sent e ==> e.names < e.s.session;
  invariant refusal: forall (e: eOpenRefused) :: sent e ==>
    !(e.s in leader().ever) && (node=e.s.node, session=e.other) in leader().ever;
  invariant refused_received: forall (r: eOpenRefused, e: eOpen) :: sent r && sent e && r.s == e.s ==> !inflight e;
  invariant refused_le: forall (e: eOpenRefused) :: sent e ==> e.s.session <= e.s.node.attempt;
  invariant names_unused: forall (n: Node) :: n.names in n.ready ==>
    lost((node=n, session=n.names)) || prior((node=n, session=n.names));
  invariant open_names_unused: forall (e: eOpen) :: sent e && e.names in e.s.node.ready ==>
    lost((node=e.s.node, session=e.names)) || prior((node=e.s.node, session=e.names));
  invariant newest_open: forall (s: tSession) :: s in leader().opened && s.session == s.node.attempt ==> open(s);
  invariant in_use_new: forall (n: Node) :: n.hasSession ==> n.since < n.session;
  invariant in_use_open: forall (n: Node) :: n.hasSession && !lost((node=n, session=n.session)) ==>
    open((node=n, session=n.session));
  invariant waiting_new: forall (n: Node, q: tReq) :: q in n.waiting ==> n.since < q.session;
  invariant replaced_lost: forall (s: tSession) :: s.node is Node && s.session in s.node.ready
    && !(s.node.hasSession && s.node.session == s.session) ==> lost(s) || prior(s);
  invariant reply_refused_lost: forall (r: eReply) :: sent r && r.refused ==>
    lost((node=r.q.node, session=r.q.session)) || prior((node=r.q.node, session=r.q.session));
  invariant settled_refused_lost: forall (r: eSettled) :: sent r && r.refused ==>
    lost((node=r.q.node, session=r.q.session)) || prior((node=r.q.node, session=r.q.session));
  invariant position_refused_lost: forall (e: ePositionRefused) :: sent e ==>
    e.s.session in e.s.node.ready && (lost(e.s) || prior(e.s));
}

// The life of a request on the leader.
Lemma requests {
  invariant log_le: forall (q: tReq) :: q in leader().log ==> leader().log[q] <= leader().tip;
  invariant given_mine: forall (q: tReq) :: q in leader().given ==> q.node is Node && q in q.node.mine;
  invariant running_given: forall (q: tReq) :: q in leader().running ==>
    q in leader().given && !(q in leader().log) && !(q in leader().closed) && !(q in leader().undecided);
  invariant undecided_given: forall (q: tReq) :: q in leader().undecided ==>
    q in leader().given && !(q in leader().log) && q in leader().left;
  invariant log_given: forall (q: tReq) :: q in leader().log ==> q in leader().given;
  invariant given_refused: forall (q: tReq) :: q in leader().given && active(q) ==>
    q in leader().closed || q in leader().running || below(q);
  invariant given_received: forall (e: ePlan) :: sent e && e.q in leader().given ==> !inflight e;
  invariant closed_mine: forall (q: tReq) :: q in leader().closed ==> q.node is Node && q in q.node.mine;
  invariant outcome_closed: forall (q: tReq) :: q in leader().outcomes ==> q in leader().closed;
  invariant outcome_na: forall (q: tReq) :: q in leader().outcomes && leader().outcomes[q] == NOT_APPLIED ==>
    !(q in leader().given);
  invariant outcome_refused: forall (q: tReq) :: q in leader().outcomes && leader().outcomes[q] == REFUSED ==>
    q in leader().given && !(q in leader().log) && !(q in leader().undecided);
  invariant outcome_committed: forall (q: tReq) :: q in leader().outcomes && leader().outcomes[q] == COMMITTED ==>
    q in leader().log;
  invariant outcome_unknown: forall (q: tReq) :: q in leader().outcomes && leader().outcomes[q] == UNKNOWN ==>
    q in leader().threw;
  // An outcome is let go of only when no commit() waits for it.
  invariant let_go: forall (q: tReq) :: q in leader().closed && !(q in leader().outcomes) ==> excused(q);
  invariant got_mine: forall (e: eGot) :: sent e ==> e.q in e.q.node.mine;
  invariant got_over: forall (e: eGot) :: sent e ==> excused(e.q);
}

// What an answer says stays true.
Lemma answers {
  invariant reply_mine: forall (r: eReply) :: sent r ==> r.q in r.q.node.mine;
  invariant reply_received: forall (r: eReply, e: ePlan) :: sent r && sent e && e.q == r.q ==> !inflight e;
  invariant reply_na: forall (r: eReply) :: sent r && r.outcome == NOT_APPLIED ==> !(r.q in leader().given);
  invariant reply_refused: forall (r: eReply) :: sent r && r.outcome == REFUSED ==>
    r.q in leader().given && !(r.q in leader().running) && !(r.q in leader().undecided);
  invariant reply_unknown: forall (r: eReply) :: sent r && r.outcome == UNKNOWN ==> r.q in leader().threw;
  invariant settled_mine: forall (q: tReq) :: q in leader().settled ==> q.node is Node && q in q.node.mine;
  invariant settled_closed: forall (q: tReq) :: q in leader().settled && active(q) ==>
    !(q in leader().running) && (q in leader().closed || below(q));
  invariant settled_in: forall (r: eSettled) :: sent r ==> r.q in leader().settled;
  invariant settled_na: forall (r: eSettled) :: sent r && r.outcome == NOT_APPLIED ==> !(r.q in leader().given);
  invariant settled_refused: forall (r: eSettled) :: sent r && r.outcome == REFUSED ==>
    r.q in leader().given && !(r.q in leader().running) && !(r.q in leader().undecided);
  invariant settled_ended: forall (r: eSettled) :: sent r && !r.refused ==> !(r.q in leader().running);
  invariant settled_unknown: forall (r: eSettled) :: sent r && r.outcome == UNKNOWN ==> excused(r.q);
  invariant told_ended: forall (s: tSession, q: tReq) ::
    s in leader().told && q in leader().running && q.node == s.node ==> q.session >= s.session;
  invariant position_told: forall (e: ePositionIs) :: sent e ==>
    e.s in leader().told && e.s.session in e.s.node.ready;
  invariant position_settled: forall (e: ePositionIs, q: tReq) :: sent e && q in e.owed ==>
    q in leader().settled || q.session < e.s.session;
  invariant position_earlier: forall (e: ePositionIs, q: tReq) ::
    sent e && q.node == e.s.node && q.session < e.s.session ==>
    !(q in leader().running) && !(q in leader().undecided);
  invariant position_ended: forall (e: ePositionIs, q: tReq) ::
    sent e && q in e.owed ==> q.node == e.s.node && !(q in leader().running) && !(q in leader().undecided);
  invariant take_told: forall (e: eTakePosition) :: sent e ==>
    e.s in leader().told && e.s.session in e.s.node.ready;
  invariant take_settled: forall (e: eTakePosition, q: tReq) :: sent e && q in e.owed ==>
    q in leader().settled || q.session < e.s.session;
  invariant take_earlier: forall (e: eTakePosition, q: tReq) ::
    sent e && q.node == e.s.node && q.session < e.s.session ==>
    !(q in leader().running) && !(q in leader().undecided);
  invariant take_ended: forall (e: eTakePosition, q: tReq) ::
    sent e && q in e.owed ==> q.node == e.s.node && !(q in leader().running) && !(q in leader().undecided);
}

// The numbers whose commit() is over, and what the leader may forget.
Lemma numbers {
  invariant lowest_key: forall (n: Node) :: n in leader().latest ==> n in leader().lowest;
  invariant low_excused: forall (e: eLowest, q: tReq) :: sent e && q in e.s.node.mine
    && q.session == e.s.session && q.num < e.low ==> excused(q);
  invariant low_next: forall (e: eLowest) :: sent e && e.s.node.hasSession
    && e.s.node.session == e.s.session ==> e.low <= e.s.node.num;
  invariant low_ready: forall (e: eLowest) :: sent e ==> e.s.session in e.s.node.ready;
  invariant below_excused: forall (q: tReq) :: q in q.node.mine && below(q) ==> excused(q);
  invariant lowest_next: forall (n: Node) :: n.hasSession && open((node=n, session=n.session)) ==>
    leader().lowest[n] <= n.num;
  invariant lowest_ready: forall (n: Node) :: n in leader().latest && leader().lowest[n] > 0 ==>
    leader().latest[n] in n.ready;
}

// The list of a node: a request leaves it only when a SETTLE for it has been answered, or
// with the process.
Lemma the_list {
  invariant off_list: forall (n: Node, q: tReq) :: q in n.returned && !(q in n.unsure) ==>
    q in leader().settled || prior((node=q.node, session=q.session));
  invariant catch_up_list: forall (e: eCatchUp, q: tReq) :: sent e && q in e.owed ==>
    q in e.node.returned && (q in e.todo || q in leader().settled || prior((node=q.node, session=q.session)));
  invariant asked_settled: forall (e: ePosition, q: tReq) :: sent e && q in e.owed ==>
    q.node == e.s.node && q in e.s.node.mine && (q in leader().settled || q.session < e.s.session);
}

Theorem safety {
  // P1: a request answered NotApplied, Conflict or TooOld is never applied, before or after.
  invariant P1_reply: forall (r: eReply) ::
    sent r && (r.outcome == NOT_APPLIED || r.outcome == REFUSED) ==> !(r.q in leader().log);
  invariant P1_settled: forall (r: eSettled) ::
    sent r && (r.outcome == NOT_APPLIED || r.outcome == REFUSED) ==> !(r.q in leader().log);

  // P2: no request is given to apply_batch twice, so none is applied twice.
  invariant P2_once: forall (q: tReq) :: !(q in leader().twice);

  // P3: a request answered Committed is applied.
  invariant P3_reply: forall (r: eReply) :: sent r && r.outcome == COMMITTED ==> r.q in leader().log;
  invariant P3_settled: forall (r: eSettled) :: sent r && r.outcome == COMMITTED ==> r.q in leader().log;

  // P4: a request of an earlier session is applied before the OPEN is answered, or never.
  // One whose apply_batch threw may still come back with resume(); P6 covers it.
  invariant P4_opened: forall (e: eOpened, q: tReq) :: sent e && q.node == e.s.node && q.session < e.s.session
    && q in leader().log && !(q in leader().left) ==> leader().log[q] <= e.at;

  // P5: a request settled in an open session is applied before the answer, or never. The
  // same exception.
  invariant P5_settled: forall (r: eSettled) :: sent r && !r.refused
    && r.q in leader().log && !(r.q in leader().left) ==> leader().log[r.q] <= r.at;

  // P6: once a catch_up() has succeeded, a read at or above `at` is conclusive for every
  // request whose commit() had returned Unknown when it was called, and for every one of
  // an earlier session: the write is there, or it never will be. Thrown writes included.
  invariant P6_unknown: forall (e: ePositionIs, q: tReq) :: sent e && q in e.owed
    && q in leader().log ==> leader().log[q] <= e.at;
  invariant P6_earlier: forall (e: ePositionIs, q: tReq) :: sent e && q.node == e.s.node
    && q.session < e.s.session && q in leader().log ==> leader().log[q] <= e.at;

  // P7: the SETTLE of a commit() that is still running is Unknown only if apply_batch
  // threw or the leader has restarted since it opened the session.
  invariant P7_known: forall (r: eSettled) :: sent r && r.outcome == UNKNOWN
    && r.q in r.q.node.waiting ==>
    r.q in leader().threw || !((node=r.q.node, session=r.q.session) in leader().opened);
}

// Each line costs one verifier run per handler, about five seconds, most of it parsing.
// `No longer proven` says that the solver could not close a goal, not that a promise can
// be broken: a run that breaks one is what the outcomes model shows.
Proof {
  prove config, sessions;
  prove in_use, requests, answers, numbers, the_list, safety using config, sessions;
  prove default using config, sessions, in_use, requests, answers, numbers, the_list, safety;
}

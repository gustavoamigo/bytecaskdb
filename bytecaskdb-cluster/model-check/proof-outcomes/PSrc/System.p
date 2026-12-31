// SPDX-License-Identifier: MIT
// > [cluster] *Commit outcomes and lost replies*
// Sessions, bounded leader-side outcome cache with monotonic min_accepted watermark,
// SETTLE, the named OPEN, catch_up, a leader that restarts and one that degrades.
// Any number of nodes, sessions, requests and restarts.
//
// "An id belongs to one running process": a Node is one id, and its restart ends the old
// process before the new one starts. Messages of the old one may still arrive.
//
// The verifier delivers a message in flight once, in any order, or never. A timeout is
// a node that goes on without the answer. That the situations of interest can happen is
// shown by the tcReach rows of the outcomes model, not here.

enum tOutcome { COMMITTED, REFUSED, NOT_APPLIED, UNKNOWN }  // REFUSED: Conflict or TooOld

// How a call of apply_batch ends. std::invalid_argument is REFUSED_BY_CHECK: nothing is
// written and the leader knows it. Any other throw does not say whether the write
// reached the file; UNDECIDED is decided by resume() or by the next open.
enum tEnd { APPLIED, REFUSED_BY_CHECK, THREW_NOTHING, THREW_APPLIED, THREW_UNDECIDED }

type tSession = (node: Node, session: int);
type tReq = (node: Node, session: int, num: int);  // stands for the plan sent under it

// Node to leader. `names` is the session an OPEN replaces, 0 for none.
event eOpen: (s: tSession, names: int);
event ePlan: (q: tReq);
event eSettle: (q: tReq);
event eGot: (q: tReq);  // the node has the outcome
event ePosition: (s: tSession, owed: set[tReq]);

// Leader to node. `at` is the leader's durable sequence when it answered, `refused` that
// the session is not open there. `owed` is a ghost: every request whose commit() had
// returned Unknown when the catch_up() that asks was called.
event eOpened: (s: tSession, at: int);
event eOpenRefused: (s: tSession, other: int);
event eReply: (q: tReq, outcome: tOutcome, at: int, refused: bool);
event eSettled: (q: tReq, outcome: tOutcome, at: int, refused: bool);
event ePositionIs: (s: tSession, at: int, owed: set[tReq]);
event ePositionRefused: (s: tSession);

// The leader to itself: healthy, and the position still to be taken.
event eTakePosition: (s: tSession, owed: set[tReq]);
// Leader-side bounded cache eviction: evicts non-running closed entries through q.num,
// advancing minAccepted[q.node] to max(minAccepted[q.node], q.num + 1).
event eEvict: (q: tReq);

// The node to itself: a catch_up() that waits until all of `todo` is settled.
event eCatchUp: (node: Node, todo: set[tReq], owed: set[tReq]);

// What happens to a leader and to a node, at any time.
event eEnd: (q: tReq, how: tEnd);
event eAnswerOpen: (s: tSession);
event eResume;
event eRestart;
event eStartOpen;
event eStartCommit;
event eStartSettle: (q: tReq);
event eGiveUp: (q: tReq);
event eStartCatchUp;
event eNodeRestart;

pure leader(): Leader;

// The environment. Each of these sends one event, and there are any number of them.
// A local has no value until it is assigned, so what is sent is arbitrary.
machine LeaderEvent {
  start state Acting {
    entry {
      var q: tReq;
      var s: tSession;
      var how: tEnd;
      if ($) { send leader(), eEnd, (q=q, how=how); }
      else if ($) { send leader(), eAnswerOpen, (s=s,); }
      else if ($) { send leader(), eEvict, (q=q,); }
      else if ($) { send leader(), eResume; }
      else { send leader(), eRestart; }
    }
  }
}

machine NodeEvent {
  start state Acting {
    entry {
      var n: Node;
      var q: tReq;
      if (n is Node) {
        if ($) { send n, eStartOpen; }
        else if ($) { send n, eStartCommit; }
        else if ($) { send n, eStartSettle, (q=q,); }
        else if ($) { send n, eGiveUp, (q=q,); }
        else if ($) { send n, eStartCatchUp; }
        else { send n, eNodeRestart; }
      }
    }
  }
}

machine Node {
  // In memory: a restart loses them.
  var isOpening: bool;
  var hasSession: bool;
  var session: int;
  var num: int;
  var names: int;  // the session the next OPEN names
  var waiting: set[tReq];  // commit() is running
  var unsure: set[tReq];   // commit() returned Unknown, and no SETTLE was answered since
  // Ghosts. A random id never repeats, here because `attempt` never goes back.
  var attempt: int;
  var since: int;       // ids up to this one are of earlier processes of the node
  var ready: set[int];  // sessions whose OPEN was answered
  var mine: set[tReq];  // plans sent
  var returned: set[tReq];  // requests whose commit() has returned Unknown, ever

  start state Running {
    // > [cluster] "A node opens one session at a time."
    // > [cluster] "All threads of a node share one session, replacing it only when the leader refuses it."
    // > [cluster] "An OPEN that gets no answer is not sent again: the next one uses a new id."
    on eStartOpen do {
      if (!hasSession) {
        attempt = attempt + 1;
        isOpening = true;
        send leader(), eOpen, (s=(node=this, session=attempt), names=names);
      }
    }
    // The answer to an OPEN the node has given up is dropped.
    on eOpened do (m: (s: tSession, at: int)) {
      if (isOpening && m.s.session == attempt) {
        isOpening = false;
        hasSession = true;
        session = m.s.session;
        num = 0;
        ready += (m.s.session);
      }
    }
    // > [cluster] "and the node opens again naming it."
    on eOpenRefused do (m: (s: tSession, other: int)) {
      if (isOpening && m.s.session == attempt) {
        isOpening = false;
        names = m.other;
      }
    }
    // > [cluster] "no plan is sent in a session before its OPEN is answered."
    // Sent once.
    on eStartCommit do {
      if (hasSession) {
        send leader(), ePlan, (q=(node=this, session=session, num=num),);
        mine += ((node=this, session=session, num=num));
        waiting += ((node=this, session=session, num=num));
        num = num + 1;
      }
    }
    // A reply that comes after commit() has returned is dropped by the transport.
    on eReply do (m: (q: tReq, outcome: tOutcome, at: int, refused: bool)) {
      if (m.q in waiting) {
        waiting -= (m.q);
        if (m.outcome == UNKNOWN) {
          unsure += (m.q);
          returned += (m.q);
        }
        if (m.refused && hasSession && m.q.session == session) {
          hasSession = false;
          names = session;
        }
        send leader(), eGot, (q=m.q,);
      }
    }
    // The deadline passes, and commit() returns Unknown.
    on eGiveUp do (m: (q: tReq)) {
      if (m.q in waiting) {
        waiting -= (m.q);
        unsure += (m.q);
        returned += (m.q);
      }
    }
    // > [cluster] "After a lost reply, the thread sends SETTLE(session, request)."
    // > [cluster] "Settle every request of this node whose commit() returned Unknown (and not commits still running on other threads)."
    on eStartSettle do (m: (q: tReq)) {
      if (m.q in waiting || m.q in unsure) {
        send leader(), eSettle, (q=m.q,);
      }
    }
    // The answer ends a commit() that is running. After commit() has returned Unknown, it
    // takes the request off the list, whatever it says.
    on eSettled do (m: (q: tReq, outcome: tOutcome, at: int, refused: bool)) {
      if (m.q in waiting || m.q in unsure) {
        if (m.q in waiting && m.outcome == UNKNOWN) {
          unsure += (m.q);
          returned += (m.q);
        } else { unsure -= (m.q); }
        waiting -= (m.q);
        if (m.refused && hasSession && m.q.session == session) {
          hasSession = false;
          names = session;
        }
        send leader(), eGot, (q=m.q,);
      }
    }
    // > [cluster] "Settle every request of this node whose commit() returned Unknown (and not commits still running on other threads)."
    // The list as it is when catch_up() is called. Any number of them may run.
    on eStartCatchUp do {
      send this, eCatchUp, (node=this, todo=unsure, owed=returned);
    }
    // The question is sent in an open session, once all of the list is settled.
    on eCatchUp do (m: (node: Node, todo: set[tReq], owed: set[tReq])) {
      if (hasSession && (forall (q: tReq) :: q in m.todo ==> !(q in unsure))) {
        send leader(), ePosition, (s=(node=this, session=session), owed=m.owed);
      } else {
        send this, eCatchUp, m;
      }
    }
    on ePositionRefused do (m: (s: tSession)) {
      if (hasSession && m.s.session == session) {
        hasSession = false;
        names = session;
      }
    }
    ignore ePositionIs;
    // > [cluster] "An OPEN names the session it replaces, or none."
    // A node that has just started names none.
    on eNodeRestart do {
      hasSession = false;
      isOpening = false;
      names = 0;
      waiting = default(set[tReq]);
      unsure = default(set[tReq]);
      since = attempt;
    }
  }
}

machine Leader {
  // The data files: the request of every write, and its place in the order in which
  // writes became part of the database.
  var log: map[tReq, int];
  var tip: int;
  // Threw after they may have reached the file. The leader is degraded while there is one.
  var undecided: set[tReq];

  // In memory: a restart loses them.
  var latest: map[Node, int];     // the node's open session: opening another ends it
  var unanswered: set[tSession];  // OPENs to answer
  var running: set[tReq];
  var outcomes: map[tReq, tOutcome];
  var closed: set[tReq];          // numbers settled or answered
  var minAccepted: map[Node, int]; // monotonic leader-side eviction watermark per open session

  // Ghosts.
  var opened: set[tSession];  // sessions opened since the leader started
  var ever: set[tSession];    // and before
  var told: set[tSession];    // sessions whose OPEN was answered
  var given: set[tReq];       // requests given to apply_batch
  var twice: set[tReq];       // and those given to it again
  var settled: set[tReq];     // requests a SETTLE was answered for
  var threw: set[tReq];       // requests whose apply_batch threw
  var left: set[tReq];        // and those that were undecided for a time
  var evicted: set[tReq];     // requests passed by minAccepted eviction

  start state Serving {
    // > [cluster] "If the leader has another open session for that node, it refuses and returns that session's id"
    // > [cluster] "Opening a session ends the same node's earlier sessions immediately"
    on eOpen do (m: (s: tSession, names: int)) {
      if (m.s.node in latest && latest[m.s.node] != m.names) {
        send m.s.node, eOpenRefused, (s=m.s, other=latest[m.s.node]);
      } else {
        latest[m.s.node] = m.s.session;
        minAccepted[m.s.node] = 0;
        unanswered += (m.s);
        opened += (m.s);
        ever += (m.s);
      }
    }
    // > [cluster] "and is answered only once their running requests have ended."
    on eAnswerOpen do (m: (s: tSession)) {
      if (m.s in unanswered && (forall (q: tReq) ::
            (q in running && q.node == m.s.node) ==> q.session == m.s.session)) {
        send m.s.node, eOpened, (s=m.s, at=tip);
        unanswered -= (m.s);
        told += (m.s);
      }
    }
    // > [cluster] "When the cache exceeds max_session_outcomes, the leader evicts the
    // > lowest-numbered non-running entry k (never evicting a running request)
    // > and sets min_accepted = max(min_accepted, k + 1)."
    on eEvict do (m: (q: tReq)) {
      var kept: set[tReq];
      var keptOutcomes: map[tReq, tOutcome];
      var next: int;
      next = m.q.num + 1;
      if (m.q in closed && m.q.node in latest && latest[m.q.node] == m.q.session &&
          minAccepted[m.q.node] <= next &&
          (forall (q: tReq) :: q in kept == (q in closed &&
            !(q.node == m.q.node && q.session == m.q.session && q.num < next))) &&
          (forall (q: tReq) :: q in keptOutcomes == (q in kept && q in outcomes)) &&
          (forall (q: tReq) :: q in keptOutcomes ==> keptOutcomes[q] == outcomes[q])) {
        minAccepted[m.q.node] = next;
        closed = kept;
        outcomes = keptOutcomes;
      }
    }
    on ePlan do (m: (q: tReq)) {
      if (!(m.q.node in latest && latest[m.q.node] == m.q.session)) {
        // > [cluster] "A plan in an unknown or ended session returns NotApplied (plans are sent once)."
        send m.q.node, eReply, (q=m.q, outcome=NOT_APPLIED, at=tip, refused=true);
      } else if (m.q in closed || m.q in running || m.q.num < minAccepted[m.q.node]) {
        // > [cluster] "Any arriving plan with request < min_accepted, or whose number is already
        // > running, settled, or answered, is refused (NotApplied)."
        send m.q.node, eReply, (q=m.q, outcome=NOT_APPLIED, at=tip, refused=false);
      } else if (undecided != default(set[tReq])) {
        // > [cluster] "A degraded leader answers NotApplied without calling apply_batch."
        closed += (m.q);
        outcomes[m.q] = NOT_APPLIED;
        send m.q.node, eReply, (q=m.q, outcome=NOT_APPLIED, at=tip, refused=false);
      } else {
        running += (m.q);
        if (m.q in given) { twice += (m.q); }
        given += (m.q);
      }
    }
    // apply_batch returns or throws.
    // > [cluster] "For each open session, the leader keeps a map of completed/settled outcomes up to NodeOptions::max_session_outcomes"
    on eEnd do (m: (q: tReq, how: tEnd)) {
      if (m.q in running) {
        running -= (m.q);
        closed += (m.q);
        if (m.how == APPLIED || m.how == THREW_APPLIED) {
          tip = tip + 1;
          log[m.q] = tip;
        }
        if (m.how == THREW_UNDECIDED) {
          undecided += (m.q);
          left += (m.q);
        }
        if (m.how == APPLIED) { outcomes[m.q] = COMMITTED; }
        else if (m.how == REFUSED_BY_CHECK) { outcomes[m.q] = REFUSED; }
        else {
          outcomes[m.q] = UNKNOWN;
          threw += (m.q);
        }
        send m.q.node, eReply, (q=m.q, outcome=outcomes[m.q], at=tip, refused=false);
      }
    }
    on eSettle do (m: (q: tReq)) {
      if (!(m.q.node in latest && latest[m.q.node] == m.q.session)) {
        // > [cluster] "A SETTLE for a non-running request below min_accepted, or in an unknown or ended session, returns Unknown."
        // The request may still run.
        settled += (m.q);
        send m.q.node, eSettled, (q=m.q, outcome=UNKNOWN, at=tip, refused=true);
      } else if (m.q in running) {
        // > [cluster] "A SETTLE for a request that is still running waits for it, even if its
        // > number is below min_accepted."
        send this, eSettle, (q=m.q,);
      } else {
        settled += (m.q);
        if (m.q in outcomes) {
          send m.q.node, eSettled, (q=m.q, outcome=outcomes[m.q], at=tip, refused=false);
        } else if (m.q in closed || m.q.num < minAccepted[m.q.node]) {
          // > [cluster] "A SETTLE for a non-running request below min_accepted, or in an unknown or ended session, returns Unknown."
          if (m.q.num < minAccepted[m.q.node]) { evicted += (m.q); }
          send m.q.node, eSettled, (q=m.q, outcome=UNKNOWN, at=tip, refused=false);
        } else {
          // > [cluster] "the leader records a NotApplied tombstone for that request number so a late arrival is refused, and returns NotApplied."
          closed += (m.q);
          outcomes[m.q] = NOT_APPLIED;
          send m.q.node, eSettled, (q=m.q, outcome=NOT_APPLIED, at=tip, refused=false);
        }
      }
    }
    // Dropping a delivered outcome still keeps the request number closed until eviction.
    on eGot do (m: (q: tReq)) {
      outcomes -= (m.q);
    }
    // > [cluster] "Run in an open session"
    // > [cluster] "On the leader: check that the engine is healthy first, then take the end of its log (including its own marker)."
    on ePosition do (m: (s: tSession, owed: set[tReq])) {
      if (!(m.s.node in latest && latest[m.s.node] == m.s.session)) {
        send m.s.node, ePositionRefused, (s=m.s,);
      } else if (undecided == default(set[tReq])) {
        send this, eTakePosition, (s=m.s, owed=m.owed);
      }
    }
    // > [cluster] "then take the end of its log (including its own marker)."
    // Anything may have happened in between; that a restart would drop this step is not used.
    on eTakePosition do (m: (s: tSession, owed: set[tReq])) {
      send m.s.node, ePositionIs, (s=m.s, at=tip, owed=m.owed);
    }
    // DB::resume(): each undecided write is in the log or gone. `after` and `last` are
    // arbitrary, and nothing happens unless they are such a log.
    on eResume do {
      var after: map[tReq, int];
      var last: int;
      if (last >= tip &&
          (forall (q: tReq) :: q in log ==> (q in after && after[q] == log[q])) &&
          (forall (q: tReq) :: (q in after && !(q in log)) ==>
            (q in undecided && tip < after[q] && after[q] <= last))) {
        log = after;
        tip = last;
        undecided = default(set[tReq]);
      }
    }
    // The process stops anywhere and starts again: the same for what was running, and
    // what was in memory is lost.
    on eRestart do {
      var after: map[tReq, int];
      var last: int;
      if (last >= tip &&
          (forall (q: tReq) :: q in log ==> (q in after && after[q] == log[q])) &&
          (forall (q: tReq) :: (q in after && !(q in log)) ==>
            ((q in running || q in undecided) && tip < after[q] && after[q] <= last))) {
        log = after;
        tip = last;
        undecided = default(set[tReq]);
        latest = default(map[Node, int]);
        unanswered = default(set[tSession]);
        running = default(set[tReq]);
        outcomes = default(map[tReq, tOutcome]);
        closed = default(set[tReq]);
        minAccepted = default(map[Node, int]);
        opened = default(set[tSession]);
      }
    }
  }
}

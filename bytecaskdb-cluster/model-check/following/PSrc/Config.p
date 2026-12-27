// SPDX-License-Identifier: MIT
// What a test case fixes: the start, the budgets, the situations it denies, and
// which rule of the design is taken away.

// The steps, by who takes them. Do() in Cluster.p says which function each one is.
enum tAct {
  // The leader
  COMMIT,
  // Any node, when the application calls it
  VACUUM,
  // A node that follows
  PULL, INGEST,
  COPY,                                          // a copy of the database in one step
  COPY_START, COPY_FILE, COPY_OPEN, COPY_QUIET,  // or file by file
  // The operator: an ordinary start, and a change of `members`
  START, COME_BACK, NEW_MEMBERS,
  // The operator: "Replacing the leader by hand"
  HAND_OVER, RESTART_NODES, CHOOSE, PROMOTE, SAVE_LIST, NAME_LEADER,
  GO_BACK,                                       // from step 4 to step 3
  // What goes wrong
  STOP, SLICE_LOST, DISK_LOST, LIST_LOST, OLD_DIRECTORY,
  PROMOTE_FAILS,                                 // a promotion fails, nothing written
  START_FAILS,                                   // the new leader does not start, or the others cannot reach it
  PROMOTE_FAILS_LATE, START_FAILS_LATE,          // the same, with the marker written
  REPAIRED
}

enum tRule {
  // Following
  NO_AHEAD_CHECK,       // the leader compares the marker only
  NO_MARKER_CHECK,      // the leader compares the sequence only
  ANYONE_ANSWERS,       // a node that does not lead answers pulls and catch_up()
  REPORTS_UNSYNCED,     // a pull reports a position that is not durable yet
  // Retention
  LEADER_VACUUMS_FREELY,    // vacuum past the package
  FOLLOWER_VACUUMS_FREELY,  // a follower keeps nothing for the others
  FOLLOWER_FREE_AT_FIRST,   // and only until its first slice, instead of 0
  SILENT_IGNORED,           // the lowest position of those that reported
  VACUUM_DROPS_HIGHEST,     // the engine rule of #949, without which positions go back
  REFUSED_COUNTS,           // the position of a refused pull counts as a report
  LOWER_SERVED,             // a pull below the member's own report is accepted
  OLD_COUNT_KEPT,           // a member that is copied again keeps its report
  LEADER_SENDS_ITS_OWN,     // the leader sends its own position as the value for vacuum
  // Copying
  COPY_KEEPS_FILES,     // a copy that starts again keeps the files it has
  COPY_OPENS_EARLY,     // the directory is opened before the copy is whole
  VACUUM_DURING_COPY,
  // Members
  NO_LIST_CHECK,
  OUTSIDER_SERVED,      // a node outside `members` is served, and holds back nothing
  LIST_ONCE,            // the lists are compared on the first pull of the node's process only
  KEEP_DIRECTORY,       // a removed node comes back with the directory it had
  INITIALIZE_OPTION,    // `initialize` is an option, still set when the leader's disk is lost
  LISTS_OVERLAP,        // a change of `members` begins before the last one has reached all
  // Replacing the leader, steps 1 and 2
  LEADER_NOT_STOPPED,
  OLD_LEADER_STARTS,    // a leader that was replaced starts as a leader again
  HANDOVER_AT_ONCE,     // the next leader has not reached the healthy one's position
  NO_RESTART,           // step 2 skipped
  // Step 3: who counts
  ANY_NODE,             // not the one with the highest position()
  TIMED_OUT_LEFT_OUT,   // a node that ends before a marker of the list does not count
  TIMED_OUT_COUNTS,     // it counts, whatever its own marker is
  NONE_LEFT_OUT,        // it does not count if neither it nor the list has a marker there
  REMOVED_IN_STEP_3,    // the directories of the nodes that do not count are removed at once
  NOTED_ASKED,          // a node with a note is asked like the others
  // Step 3: two nodes that count differ
  NOTED_KEPT,           // the one with a note is kept
  LOWER_KEPT,           // both have one: the one whose first note is lower is kept
  LATEST_COMPARED,      // both have one: where they end is compared, not their first notes
  WRONG_ONE_OUT,        // the list was wrong, and the operator leaves out the wrong node
  NO_PAIRS,             // they are not compared at all
  // Step 3: no node counts
  NOBODY_ELSE,          // nobody may be promoted then
  OUTSIDERS_STAY_OUT,   // nor a node that was taken out of `members`
  // Step 4
  ABANDONED_NOTED,      // a node that is promoted when no node counts gets a note too
  SERVES_EARLY,         // the promoted node leads before its list is saved
  NOTED_AFTERWARDS,     // the node is noted when its promotion has returned, not before
  NOTES_KEPT,           // the notes are not dropped when a list is saved
  NOTE_OUTLIVES_DISK,   // nor with the directory of their node
  PROMOTE_EMPTY,        // Node::promote takes a directory without a data file
  FAILED_COUNTS,        // a node that cannot be promoted, or not started as leader, still counts
  REPAIRED_LEFT_OUT,    // it does not count any more, also when it is repaired
  OLD_LIST_DROPPED,     // the old list is thrown away at the promotion
  NOT_LISTED,           // no list is kept
  LAST_MARKER,          // the list is the last marker only
  ABANDONED_KEPT,       // the markers are added to the list, and none is taken out
  MARKER_LEAVES_GAP,    // a promotion's marker is above durable_sequence() + 1
  // Step 5
  OLD_LIST_BACK,        // a leader that cannot be started: back to step 1 with the list of before
  UNCOUNTED_KEPT,       // a node that did not count keeps its directory
  COPIED_AT_ONCE,       // the next directory is removed before the last copy is complete
  // An ordinary start: the leader opens in Mode::Leader, and its marker comes with its first write
  MARKER_AT_FIRST_WRITE,
  // The operator is wrong: a node that he thinks is lost comes back
  GIVEN_UP_EARLY,
  // The first half of F8 is not judged, to see what it costs
  UNCOUNTED_GOES_ON
}

type tStep = (act: tAct, n: int);

type tCfg = (
  // Every node holds the first at[n] units of `units`; -1 is an empty directory.
  // Node 0 leads. `lists` are the member lists the operator applies in turn.
  units: seq[tKind], at: seq[int], lists: seq[set[int]],
  writes: seq[tKind],                      // the writes to come, in order
  // How often each of these may happen
  stops: int, replaces: int, losses: int, disks: int, fails: int, listsLost: int,
  quiet: int,                              // a copy goes quiet
  restores: int,                           // a directory goes back to sequence 2
  split: bool,                             // a slice is in flight between leader and node
  vacuum: bool,
  slowCopy: int,                           // 0: a copy is one step; else the last sequence of its first file
  planned: bool,                           // the old leader is healthy and hands over
  stale: bool,                             // nodes may run with the configuration of before a replacement
  rules: set[tRule],
  steps: seq[tStep],                       // done first; everything enabled after them
  freely: bool,                            // go on after the script
  deny: set[string]                        // situations that must not be reachable
);

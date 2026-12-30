// SPDX-License-Identifier: MIT
// What the four machines of this model share. Each is one machine that holds the whole
// system and takes one step at a time: it lists the steps that may come next, and the
// checker chooses among them.

event eStep;

// A plan that a node has sent to the leader.
enum tRequest {
  InFlight,   // on its way: it may still be applied
  Applied,
  Refused,    // Conflict or TooOld
  Dead,       // it will never be applied
  Thrown      // apply_batch threw: the write may be in the file
}

// What the client knows of the one row it wants.
enum tBelief { MayInsert, HasRow, Unsure }

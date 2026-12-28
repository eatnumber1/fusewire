\* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
-------------------------- MODULE MCring_server --------------------------
(* What the configurations of ring_server give its constants.              *)
EXTENDS ring_server

CONSTANTS a, b, r1, r2, r3, r4

OneLane == {a}
TwoLanes == {a, b}
NoRequests == {}

AllOnA == [r \in Requests |-> a]
\* r1 and r2 come to one CPU, and the others to the other.
OnBoth == [r \in Requests |-> IF r \in {r1, r2} THEN a ELSE b]

WaitForNone == [r \in Requests |-> {}]
\* Locks: the last request is the unlock that the others wait for.
WaitForLast ==
  LET last == IF r4 \in Requests THEN r4 ELSE r3 IN
  [r \in Requests |-> IF r = last THEN {} ELSE {last}]
\* The same, but for the first, which waits for nothing.
SecondWaitsForLast ==
  [r \in Requests |-> IF r = r2 THEN {r3} ELSE {}]
=============================================================================

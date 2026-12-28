\* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
---------------------------- MODULE kernel_holds ----------------------------
(***************************************************************************)
(* The lookups of a node, counted by the kernel and by the server, while   *)
(* replies go one way and forgets another.  README.md says what is         *)
(* modelled and what is not.                                               *)
(*                                                                         *)
(* The server: fusewire/kernel_holds.cc, file_system.cc and                *)
(* device_messages.cc.  The kernel: fs/fuse/dir.c, inode.c, readdir.c and  *)
(* dev.c, Linux v6.18.                                                     *)
(*                                                                         *)
(* There is one node beside the root: nothing that is counted for one node *)
(* depends on another.  Each program makes one request at a time, which    *)
(* one slot serves, so a program and its slot are one process here.  The   *)
(* slots may be of one thread or of several: the steps are those between   *)
(* which another thread can come.                                          *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
  Programs,
  MaxRequests,   \* How many requests all of them make.
  ForgetsFirst,  \* RequestServer::ForgetsFirst.
  Mistake        \* "none", or a mistake that the model has to find.

ASSUME /\ MaxRequests \in Nat
       /\ ForgetsFirst \in BOOLEAN
       /\ Mistake \in {"none", "count after the reply",
                       "release the lock early", "take any entry",
                       "drop a forget of the ring"}

VARIABLES
  \* The kernel.
  nlookup,   \* fuse_inode::nlookup of the node, 0 when it has no inode.
  forgets,   \* The forgets that a read of /dev/fuse gives, each with its
             \* number and its count of lookups.
  made,      \* How many requests were made.
  numbered,  \* How many forgets were queued.
  \* A program and its request.
  pc,        \* "idle", then the request's way: "sent", "forgets", "find",
             \* "method", "record", "reply", "answered".
  kind,      \* "lookup" of the node's name, "entry" of a READDIRPLUS, "id" for
             \* LookupId, "use" for one that names the node, "forget" for the
             \* FUSE_FORGET that comes as a request.
  gives,     \* What the reply has: "none", "node", or "invalid" for an entry
             \* that the kernel refuses.
  before,    \* The numbers of the forgets that were queued before the request
             \* and that the server had not served.
  \* The server.
  lookups,   \* KernelHolds::HeldNode::lookups, 0 when it is not in the map.
  holder,    \* Who has the lock of DeviceMessages: a program (its slot),
             \* "reader" or "none".
  message,   \* What was read under the lock, or <<>>.
  late       \* The lookups that a mistaken server has still to count.

vars == <<nlookup, forgets, made, numbered, pc, kind, gives, before, lookups,
          holder, message, late>>
kernelVars == <<nlookup, forgets, made, numbered>>
deviceVars == <<holder, message, late>>

Kinds == {"lookup", "entry", "id", "use", "forget"}
GivesNode == {"lookup", "entry", "id"}

RECURSIVE Sum(_)
Sum(queue) == IF queue = <<>> THEN 0 ELSE Head(queue).count + Sum(Tail(queue))
Unserved == {forgets[i].number : i \in DOMAIN forgets}
            \cup (IF message = <<>> THEN {} ELSE {message[1].number})

Init ==
  /\ nlookup = 0
  /\ forgets = <<>>
  /\ made = 0
  /\ numbered = 0
  /\ pc = [p \in Programs |-> "idle"]
  /\ kind = [p \in Programs |-> "use"]
  /\ gives = [p \in Programs |-> "none"]
  /\ before = [p \in Programs |-> {}]
  /\ lookups = 0
  /\ holder = "none"
  /\ message = <<>>
  /\ late = 0

-----------------------------------------------------------------------------
(* The kernel.                                                              *)

\* fuse_queue_forget.
QueueForget(count) ==
  /\ numbered' = numbered + 1
  /\ forgets' = Append(forgets, [number |-> numbered + 1, count |-> count])

\* `p` makes a request.  One that names the node has a reference to its inode.
\* The kernel looks up a number only when it has no inode of it
\* (fuse_get_dentry).
Send(p, k) ==
  /\ pc[p] = "idle"
  /\ made < MaxRequests
  /\ k = "use" => nlookup > 0
  /\ k = "id" => nlookup = 0
  /\ k # "forget"
  /\ made' = made + 1
  /\ pc' = [pc EXCEPT ![p] = "sent"]
  /\ kind' = [kind EXCEPT ![p] = k]
  /\ gives' = [gives EXCEPT ![p] = "none"]
  /\ before' = [before EXCEPT ![p] = Unserved]
  /\ UNCHANGED <<nlookup, forgets, numbered, lookups, deviceVars>>

\* fuse_evict_inode: no request has a reference to the inode.
Evict ==
  /\ nlookup > 0
  /\ \A p \in Programs : pc[p] = "idle" \/ kind[p] # "use"
  /\ QueueForget(nlookup)
  /\ nlookup' = 0
  /\ UNCHANGED <<made, pc, kind, gives, before, lookups, deviceVars>>

\* The program goes on with its reply.  With a node the kernel counts a lookup,
\* or cannot use the reply and gives it back: in a forget
\* (fuse_lookup_name, fuse_dentry_revalidate), or for an entry of a READDIRPLUS
\* in a request (fuse_force_forget).  It drops an invalid entry of a lookup
\* without a word.
TakeReply(p) ==
  /\ pc[p] = "answered"
  /\ LET Done == pc' = [pc EXCEPT ![p] = "idle"]
         GiveBack ==
           /\ pc' = [pc EXCEPT ![p] = "sent"]
           /\ kind' = [kind EXCEPT ![p] = "forget"]
           /\ before' = [before EXCEPT ![p] = Unserved]
           /\ UNCHANGED <<nlookup, forgets, numbered>>
     IN
     CASE gives[p] = "none" ->
            /\ Done
            /\ UNCHANGED <<nlookup, forgets, numbered, kind, before>>
       [] gives[p] = "node" ->
            \/ /\ nlookup' = nlookup + 1
               /\ Done
               /\ UNCHANGED <<forgets, numbered, kind, before>>
            \/ /\ kind[p] # "entry"
               /\ QueueForget(1)
               /\ Done
               /\ UNCHANGED <<nlookup, kind, before>>
            \/ /\ kind[p] = "entry"
               /\ GiveBack
       [] gives[p] = "invalid" ->
            IF kind[p] = "entry" THEN GiveBack
            ELSE /\ Done
                 /\ UNCHANGED <<nlookup, forgets, numbered, kind, before>>
  /\ gives' = [gives EXCEPT ![p] = "none"]
  /\ UNCHANGED <<made, lookups, deviceVars>>

-----------------------------------------------------------------------------
(* DeviceMessages::ServeOne, by the coroutine that reads the device or by a *)
(* slot that serves the forgets first.                                      *)

\* KernelHolds::Forget.
Forgotten(count) == IF count < lookups THEN lookups - count ELSE 0

ReadMessage(who) ==
  /\ holder = "none"
  /\ message = <<>>
  /\ forgets # <<>>
  /\ message' = <<Head(forgets)>>
  /\ forgets' = Tail(forgets)
  /\ holder' = IF Mistake = "release the lock early" THEN "none" ELSE who
  /\ UNCHANGED late
ServeMessage ==
  /\ message # <<>>
  /\ lookups' = Forgotten(message[1].count)
  /\ message' = <<>>
  /\ holder' = "none"
  /\ UNCHANGED <<late, kernelVars, pc, kind, gives, before>>

ReaderReads ==
  /\ ReadMessage("reader")
  /\ UNCHANGED <<nlookup, made, numbered, pc, kind, gives, before, lookups>>

-----------------------------------------------------------------------------
(* A slot.                                                                  *)

\* AfterForgets::Serve.
Take(p) ==
  /\ pc[p] = "sent"
  /\ pc' = [pc EXCEPT ![p] = IF ForgetsFirst THEN "forgets" ELSE "find"]
  /\ UNCHANGED <<kernelVars, kind, gives, before, lookups, deviceVars>>
SlotReads(p) ==
  /\ pc[p] = "forgets"
  /\ ReadMessage(p)
  /\ UNCHANGED <<nlookup, made, numbered, pc, kind, gives, before, lookups>>
FindsDeviceEmpty(p) ==
  /\ pc[p] = "forgets"
  /\ holder = "none"
  /\ forgets = <<>>
  /\ pc' = [pc EXCEPT ![p] = "find"]
  /\ UNCHANGED <<kernelVars, kind, gives, before, lookups, deviceVars>>

\* What comes before the file system's method: the node is found, for a request
\* that names it.  ForgetOfARing has no method.
Find(p) ==
  /\ pc[p] = "find"
  /\ IF kind[p] = "forget"
       THEN /\ lookups' = IF Mistake = "drop a forget of the ring" THEN lookups
                          ELSE Forgotten(1)
            /\ pc' = [pc EXCEPT ![p] = "answered"]
       ELSE /\ pc' = [pc EXCEPT ![p] = "method"]
            /\ UNCHANGED lookups
  /\ UNCHANGED <<kernelVars, kind, gives, before, deviceVars>>

\* The method gives a node, none, or what the kernel refuses.  Check refuses the
\* last, but for an entry of a READDIRPLUS, which the kernel gives back.
Method(p) ==
  /\ pc[p] = "method"
  /\ \E given \in IF kind[p] \in GivesNode THEN {"none", "node", "invalid"}
                  ELSE {"none"} :
       gives' = [gives EXCEPT ![p] =
                   IF /\ given = "invalid"
                      /\ kind[p] # "entry"
                      /\ Mistake # "take any entry"
                     THEN "none"
                     ELSE given]
  /\ pc' = [pc EXCEPT ![p] = "record"]
  /\ UNCHANGED <<kernelVars, kind, before, lookups, deviceVars>>

\* KernelHolds::AddLookup.
Record(p) ==
  /\ pc[p] = "record"
  /\ pc' = [pc EXCEPT ![p] = "reply"]
  /\ lookups' = IF gives[p] = "none" \/ Mistake = "count after the reply"
                  THEN lookups ELSE lookups + 1
  /\ UNCHANGED <<kernelVars, kind, gives, before, deviceVars>>
Reply(p) ==
  /\ pc[p] = "reply"
  /\ pc' = [pc EXCEPT ![p] = "answered"]
  /\ late' = IF gives[p] # "none" /\ Mistake = "count after the reply"
               THEN late + 1 ELSE late
  /\ UNCHANGED <<kernelVars, kind, gives, before, lookups, holder, message>>
CountLate ==
  /\ late > 0
  /\ late' = late - 1
  /\ lookups' = lookups + 1
  /\ UNCHANGED <<kernelVars, pc, kind, gives, before, holder, message>>

-----------------------------------------------------------------------------
SlotStep(p) == \/ Take(p) \/ SlotReads(p) \/ FindsDeviceEmpty(p) \/ Find(p)
               \/ Method(p) \/ Record(p) \/ Reply(p)
Next ==
  \/ \E p \in Programs : \/ \E k \in Kinds : Send(p, k)
                         \/ TakeReply(p) \/ SlotStep(p)
  \/ Evict \/ ReaderReads \/ ServeMessage \/ CountLate

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
(* What is to hold.                                                         *)

TypeOK ==
  /\ nlookup \in Nat /\ lookups \in Nat
  /\ made \in 0..MaxRequests /\ numbered \in Nat /\ late \in Nat
  /\ \A i \in DOMAIN forgets : forgets[i].number \in 1..numbered
  /\ pc \in [Programs -> {"idle", "sent", "forgets", "find", "method",
                          "record", "reply", "answered"}]
  /\ kind \in [Programs -> Kinds]
  /\ gives \in [Programs -> {"none", "node", "invalid"}]
  /\ \A p \in Programs : before[p] \subseteq 1..numbered
  /\ holder \in Programs \cup {"reader", "none"}
  /\ Len(message) <= 1

\* A request that names the node finds it: no program gets ESTALE for a file
\* that it has.
NodeFound ==
  \A p \in Programs : pc[p] = "find" /\ kind[p] = "use" => lookups > 0

\* The server counts what the kernel holds, and what is under way between them:
\* so it keeps no node for ever, and lets go of none that the kernel has.
UnderWay ==
  Cardinality({p \in Programs :
                 \/ pc[p] \in {"reply", "answered"} /\ gives[p] # "none"
                 \/ /\ kind[p] = "forget"
                    /\ pc[p] \in {"sent", "forgets", "find"}})
  + Sum(forgets) + Sum(message)
CountsAgree == lookups = nlookup + UnderWay

\* What ForgetsFirst promises a file system: when its method runs, every forget
\* that the kernel queued before the request is served.
ForgetsServedFirst ==
  ForgetsFirst =>
    \A p \in Programs :
      pc[p] = "method" => before[p] \cap Unserved = {}
=============================================================================

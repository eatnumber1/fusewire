\* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
---------------------------- MODULE kernel_holds ----------------------------
(***************************************************************************)
(* The lookups of a node, counted by the kernel and by the server, while   *)
(* replies go one way and forgets another.  README.md says what is         *)
(* modelled and what is not.                                               *)
(*                                                                         *)
(* The server: fusewire/kernel_holds.h, file_system_server.h and           *)
(* device_messages.cc.  The kernel: fs/fuse/dir.c, inode.c, readdir.c and  *)
(* dev.c, Linux v6.18.  What the kernels do with the lookup of an entry,   *)
(* and with those of an inode that they let go of, is not written here: it *)
(* is in kernel_lookups, which is made from kernel/extract/table.txt, of   *)
(* each release that it has.                                               *)
(*                                                                         *)
(* There is one node beside the root: nothing that is counted for one node *)
(* depends on another.  Each program makes one request at a time, which    *)
(* one slot serves, so a program and its slot are one process here.  The   *)
(* slots may be of one thread or of several: the steps are those between   *)
(* which another thread can come.                                          *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets, TLC, kernel_lookups

CONSTANTS
  Programs,
  Threads,       \* The threads: DeviceMessages::Serve of each reads, and each
                 \* serves slots.
  MaxRequests,   \* How many requests all of them make.
  ForgetsFirst,  \* RequestServer::ForgetsFirst.
  Mistake        \* "none", or a mistake that the model has to find.

ASSUME /\ MaxRequests \in Nat
       /\ ForgetsFirst \in BOOLEAN
       /\ Mistake \in {"none", "count after the reply",
                       "do not wait for a reader", "take any entry",
                       "count no invalid entry",
                       "read beside another of the thread",
                       "drop a forget of the ring", "drop a cancelled request",
                       "do not wait for the file system"}

VARIABLES
  \* The kernel.
  nlookup,   \* fuse_inode::nlookup of the node, 0 when it has no inode.
  forgets,   \* The forgets that a read of /dev/fuse gives, each with its
             \* number and its count of lookups.
  made,      \* How many requests were made.
  numbered,  \* How many forgets were queued.
  \* A program and its request.
  pc,        \* "idle", then the request's way: "sent", "forgets", "wait",
             \* "find", "method", "record", "reply", "answered".
  kind,      \* "lookup" of the node's name, "entry" of a READDIRPLUS, "id" for
             \* LookupId, "use" for one that names the node, "forget" for the
             \* FUSE_FORGET that comes as a request.
  gives,     \* What the reply has: "none", "node", or "invalid" for an entry
             \* that the kernel refuses.
  before,    \* The numbers of the forgets that were queued before the request
             \* and that the server had not served.
  \* The server.
  lookups,   \* KernelHolds::HeldNode::lookups, 0 when it is not in the map.
  message,   \* [Readers -> ...]: what each has read and not served, or <<>>.
             \* Its count is 0 once the lookups are taken back, while the file
             \* system does what follows (FileSystem's Forgotten).
  thread,    \* [Programs -> Threads]: whose slot serves it.  Never changes.
  begun,     \* [Threads -> BOOLEAN]: Thread::of_request, whether one of the
             \* thread's slots has read a message and is not done with it.
  waits,     \* What each program's slot waits for: the numbers of the forgets
             \* that others had read when it found the device empty.
  late       \* The lookups that a mistaken server has still to count.

vars == <<nlookup, forgets, made, numbered, pc, kind, gives, before, lookups,
          message, thread, begun, waits, late>>
kernelVars == <<nlookup, forgets, made, numbered>>
deviceVars == <<message, thread, begun, waits, late>>

\* Who reads /dev/fuse: a thread, or a slot that serves the forgets first.
Readers == Threads \cup Programs

Kinds == {"lookup", "entry", "id", "use", "forget"}
GivesNode == {"lookup", "entry", "id"}
\* The request whose reply has the node.
RequestOf(k) == IF k = "entry" THEN "FUSE_READDIRPLUS" ELSE "FUSE_LOOKUP"
ASSUME \A k \in GivesNode :
         RequestOf(k) \in DropsInvalidAnyKernel \cup TakesInvalidAnyKernel

RECURSIVE Sum(_)
Sum(queue) == IF queue = <<>> THEN 0 ELSE Head(queue).count + Sum(Tail(queue))
\* The lookups in what the readers `some` have read.
RECURSIVE SumOf(_)
SumOf(some) ==
  IF some = {} THEN 0
  ELSE LET w == CHOOSE v \in some : TRUE IN
       Sum(message[w]) + SumOf(some \ {w})
\* The numbers of those that are read and not served.
Taken == {message[w][1].number : w \in {v \in Readers : message[v] # <<>>}}
\* Those that DeviceMessages::NextUnderWay knows of.
Seen(w) == /\ message[w] # <<>>
           /\ w \in Programs => begun[thread[w]]
           /\ Mistake = "do not wait for the file system"
                => message[w][1].count > 0
SeenTaken == {message[w][1].number : w \in {v \in Readers : Seen(v)}}
Unserved == {forgets[i].number : i \in DOMAIN forgets}
            \cup Taken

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
  /\ message = [w \in Readers |-> <<>>]
  /\ thread \in [Programs -> Threads]
  /\ begun = [t \in Threads |-> FALSE]
  /\ waits = [p \in Programs |-> {}]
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
  /\ \E count \in IF EvictForgetsAllEveryKernel THEN {nlookup} ELSE 1..nlookup :
       QueueForget(count)
  /\ nlookup' = 0
  /\ UNCHANGED <<made, pc, kind, gives, before, lookups, deviceVars>>

\* The program goes on with its reply.  With a node the kernel counts a lookup,
\* or cannot use the reply and gives it back: in a forget
\* (fuse_lookup_name, fuse_dentry_revalidate), or for an entry of a READDIRPLUS
\* in a request (fuse_force_forget).  An invalid entry it drops without a word
\* (fuse_lookup_name), or does the same with as with a valid one
\* (fuse_dentry_revalidate counts its lookup before it looks at the attributes):
\* so no count of the server's for it is right.
TakeReply(p) ==
  /\ pc[p] = "answered"
  /\ LET request == RequestOf(kind[p])
         Done == pc' = [pc EXCEPT ![p] = "idle"] /\ UNCHANGED <<kind, before>>
         Drop == Done /\ UNCHANGED <<nlookup, forgets, numbered>>
         Take ==
           \/ /\ nlookup' = nlookup + 1
              /\ Done
              /\ UNCHANGED <<forgets, numbered>>
           \/ /\ request \in ForgetsByQueueAnyKernel
              /\ QueueForget(1)
              /\ Done
              /\ UNCHANGED nlookup
           \/ /\ request \in ForgetsByRequestAnyKernel
              /\ pc' = [pc EXCEPT ![p] = "sent"]
              /\ kind' = [kind EXCEPT ![p] = "forget"]
              /\ before' = [before EXCEPT ![p] = Unserved]
              /\ UNCHANGED <<nlookup, forgets, numbered>>
     IN
     CASE gives[p] = "none" -> Drop
       [] gives[p] = "node" -> Take
       [] gives[p] = "invalid" ->
            \/ request \in DropsInvalidAnyKernel /\ Drop
            \/ request \in TakesInvalidAnyKernel /\ Take
  /\ gives' = [gives EXCEPT ![p] = "none"]
  /\ UNCHANGED <<made, lookups, deviceVars>>

-----------------------------------------------------------------------------
(* DeviceMessages, by the coroutine of a thread that reads the device or by *)
(* a slot that serves the forgets first.                                    *)

\* KernelHolds::Forget.
Forgotten(count) == IF count < lookups THEN lookups - count ELSE 0

\* DeviceMessages::Read.  UnderWay::Begin comes before it, so who finds the
\* device empty after it sees that `who` has a message.
ReadMessage(who) ==
  /\ message[who] = <<>>
  /\ forgets # <<>>
  /\ message' = [message EXCEPT ![who] = <<Head(forgets)>>]
  /\ forgets' = Tail(forgets)
  /\ UNCHANGED <<thread, waits, late>>
\* The first part of FileSystemServer::Forget.
TakeBack(who) ==
  /\ message[who] # <<>>
  /\ message[who][1].count > 0
  /\ lookups' = Forgotten(message[who][1].count)
  /\ message' = [message EXCEPT ![who][1].count = 0]
  /\ UNCHANGED <<begun, thread, waits, late, kernelVars, pc, kind, gives, before>>
\* The rest, which may wait, and with its end UnderWay::End.
EndMessage(who) ==
  /\ message[who] # <<>>
  /\ message[who][1].count = 0
  /\ message' = [message EXCEPT ![who] = <<>>]
  /\ begun' = IF who \in Programs THEN [begun EXCEPT ![thread[who]] = FALSE]
              ELSE begun
  /\ UNCHANGED <<thread, waits, late, kernelVars, pc, kind, gives, before,
                 lookups>>

ThreadReads(t) ==
  /\ ReadMessage(t)
  /\ UNCHANGED <<begun, nlookup, made, numbered, pc, kind, gives, before, lookups>>

-----------------------------------------------------------------------------
(* A slot.                                                                  *)

\* AfterForgets::Serve, and DeviceMessages::ServeThoseThere.
Take(p) ==
  /\ pc[p] = "sent"
  /\ pc' = [pc EXCEPT ![p] = IF ForgetsFirst THEN "forgets" ELSE "find"]
  /\ UNCHANGED <<kernelVars, kind, gives, before, lookups, deviceVars>>
SlotReads(p) ==
  /\ pc[p] = "forgets"
  /\ ~begun[thread[p]] \/ Mistake = "read beside another of the thread"
  /\ ReadMessage(p)
  /\ begun' = [begun EXCEPT ![thread[p]] = TRUE]
  /\ UNCHANGED <<nlookup, made, numbered, pc, kind, gives, before, lookups>>
FindsDeviceEmpty(p) ==
  /\ pc[p] = "forgets"
  /\ message[p] = <<>>
  /\ forgets = <<>>
  /\ pc' = [pc EXCEPT ![p] = "wait"]
  /\ waits' = [waits EXCEPT ![p] =
                 IF Mistake = "do not wait for a reader" THEN {} ELSE SeenTaken]
  /\ UNCHANGED <<kernelVars, kind, gives, before, lookups, message, thread, begun,
                 late>>
OthersAreDone(p) ==
  /\ pc[p] = "wait"
  /\ waits[p] \cap SeenTaken = {}
  /\ pc' = [pc EXCEPT ![p] = "find"]
  /\ waits' = [waits EXCEPT ![p] = {}]
  /\ UNCHANGED <<kernelVars, kind, gives, before, lookups, message, thread, begun,
                 late>>

\* A signal or the end of the connection cancels the request as it waits.  It
\* is served all the same, and has no promise of the forgets before it.  It may
\* also wait before it has found the device empty: for another request of its
\* thread that has read a message.  The one that has read it serves all of it.
CancelWait(p) ==
  /\ pc[p] \in {"forgets", "wait"}
  /\ message[p] = <<>>
  /\ pc' = [pc EXCEPT ![p] = IF Mistake = "drop a cancelled request"
                               THEN "answered" ELSE "find"]
  /\ waits' = [waits EXCEPT ![p] = {}]
  /\ before' = [before EXCEPT ![p] = {}]
  /\ UNCHANGED <<kernelVars, kind, gives, lookups, message, thread, begun, late>>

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
                      /\ Mistake \notin {"take any entry",
                                         "count no invalid entry"}
                     THEN "none"
                     ELSE given]
  /\ pc' = [pc EXCEPT ![p] = "record"]
  /\ UNCHANGED <<kernelVars, kind, before, lookups, deviceVars>>

\* Whether the server counts a lookup for the reply.
Counted(p) == \/ gives[p] = "node"
              \/ /\ gives[p] = "invalid"
                 /\ kind[p] = "entry" \/ Mistake # "count no invalid entry"

\* KernelHolds::AddLookup.
Record(p) ==
  /\ pc[p] = "record"
  /\ pc' = [pc EXCEPT ![p] = "reply"]
  /\ lookups' = IF ~Counted(p) \/ Mistake = "count after the reply"
                  THEN lookups ELSE lookups + 1
  /\ UNCHANGED <<kernelVars, kind, gives, before, deviceVars>>
Reply(p) ==
  /\ pc[p] = "reply"
  /\ pc' = [pc EXCEPT ![p] = "answered"]
  /\ late' = IF Counted(p) /\ Mistake = "count after the reply"
               THEN late + 1 ELSE late
  /\ UNCHANGED <<kernelVars, kind, gives, before, lookups, message, thread, begun,
                 waits>>
CountLate ==
  /\ late > 0
  /\ late' = late - 1
  /\ lookups' = lookups + 1
  /\ UNCHANGED <<kernelVars, pc, kind, gives, before, message, thread, begun, waits>>

-----------------------------------------------------------------------------
SlotStep(p) == \/ Take(p) \/ SlotReads(p) \/ FindsDeviceEmpty(p)
               \/ OthersAreDone(p) \/ CancelWait(p) \/ Find(p)
               \/ Method(p) \/ Record(p) \/ Reply(p)
Next ==
  \/ \E p \in Programs : \/ \E k \in Kinds : Send(p, k)
                         \/ TakeReply(p) \/ SlotStep(p)
  \/ \E t \in Threads : ThreadReads(t)
  \/ \E w \in Readers : TakeBack(w) \/ EndMessage(w)
  \/ Evict \/ CountLate

Spec == Init /\ [][Next]_vars

\* Which program or thread is which does not matter, so TLC looks at one of the
\* states that differ in that alone.
Alike == Permutations(Programs) \cup Permutations(Threads)

-----------------------------------------------------------------------------
(* What is to hold.                                                         *)

TypeOK ==
  /\ nlookup \in Nat /\ lookups \in Nat
  /\ made \in 0..MaxRequests /\ numbered \in Nat /\ late \in Nat
  /\ \A i \in DOMAIN forgets : forgets[i].number \in 1..numbered
  /\ pc \in [Programs -> {"idle", "sent", "forgets", "wait", "find",
                          "method", "record", "reply", "answered"}]
  /\ kind \in [Programs -> Kinds]
  /\ gives \in [Programs -> {"none", "node", "invalid"}]
  /\ \A p \in Programs : before[p] \subseteq 1..numbered
  /\ \A w \in Readers : Len(message[w]) <= 1
  /\ thread \in [Programs -> Threads] /\ begun \in [Threads -> BOOLEAN]
  /\ \A p \in Programs : waits[p] \subseteq 1..numbered

\* A request that names the node finds it: no program gets ESTALE for a file
\* that it has.
NodeFound ==
  \A p \in Programs : pc[p] = "find" /\ kind[p] = "use" => lookups > 0

\* The server counts what the kernel holds, and what is under way between them:
\* so it keeps no node for ever, and lets go of none that the kernel has.
UnderWay ==
  Cardinality({p \in Programs :
                 \/ pc[p] \in {"reply", "answered"} /\ Counted(p)
                 \/ /\ kind[p] = "forget"
                    /\ pc[p] \in {"sent", "forgets", "wait", "find"}})
  + Sum(forgets) + SumOf(Readers)
CountsAgree == lookups = nlookup + UnderWay

\* What ForgetsFirst promises a file system: when its method runs, every forget
\* that the kernel queued before the request is served, and the file system has
\* done what follows it.
ForgetsServedFirst ==
  ForgetsFirst =>
    \A p \in Programs :
      pc[p] = "method" => before[p] \cap Unserved = {}
=============================================================================

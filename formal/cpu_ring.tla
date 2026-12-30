\* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
------------------------------ MODULE cpu_ring ------------------------------
(* The ring threads of one CPU, which make calls that may block themselves.  *)
(* This is the design, which the server does not have yet.  README.md says   *)
(* what is modelled and what is not.                                         *)
(*                                                                           *)
(* What has not started, and each reply that is not sent, is on a list of    *)
(* the CPU, and a thread that runs claims one request at a time.  Before a   *)
(* call it fills its empty slots with requests that it has the kernel send   *)
(* (no-ops: FUSE_NOTIFY_RETRIEVE), so that none can come to it, and wakes    *)
(* another thread if none runs.                                              *)
(*                                                                           *)
(* A slot is bound to a ring only while it is empty or its request has not   *)
(* been taken from the ring.  The kernel gives a request to the slot that    *)
(* was freed last, or queues it, and a commit fetches what is queued.        *)
(* A call may never return: nothing here assumes that it does.               *)
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS Threads, Slots, Programs,
          FirstSlots,  \* Those that the CPU has from the start.
          Blockers,    \* The programs whose requests may block.
          Mistake      \* One that the model has to find, or "none".

VARIABLES
  slot,   \* Of each slot: st, the thread or "cpu" that has it, and its item.
  free,   \* The empty slots, the one freed last first.
  queue,  \* What waits in the kernel for a slot.
  sent,   \* The programs that wait for a reply.
  pc,     \* Where each thread is.
  state,  \* What the others see of it, under the lock: runs, waits or calls.
  open,   \* How many it said it had but for started ones, under the lock.
  mail,   \* Whether a wake is in its ring.
  todo,   \* Its requests that have not started.
  cur,    \* The slot of the request that it is at.
  fills,  \* The no-ops that it asked for and has not got.
  tries,
  list    \* The requests that have not started and are given to any thread.

vars == <<slot, free, queue, sent, pc, state, open, mail, todo, cur, fills,
          tries, list>>

NoOp == "no-op"
Nil == "nil"
Cpu == "cpu"
MostTries == Cardinality(Slots) + 1

Own(t) == {s \in Slots : slot[s].at = t}
In(t, st) == {s \in Own(t) : slot[s].st = st}
Held == In(Cpu, "held")
Given == In(Cpu, "arrived") \cup In(Cpu, "answered")
Started(t) == In(t, "pooled") \cup In(t, "done")
RECURSIVE SeqOf(_)
SeqOf(set) == IF set = {} THEN <<>>
              ELSE LET s == CHOOSE x \in set : TRUE IN <<s>> \o SeqOf(set \ {s})
Pick(set, n) == CHOOSE x \in SUBSET set : Cardinality(x) = n
Min(a, b) == IF a < b THEN a ELSE b
Put(set, st, at) == [s \in Slots |->
    IF s \in set THEN [slot[s] EXCEPT !.st = st, !.at = at] ELSE slot[s]]

Init ==
  \E first \in Threads :
    /\ slot = [s \in Slots |-> IF s \in FirstSlots
                 THEN [st |-> "empty", at |-> first, item |-> Nil]
                 ELSE [st |-> "none", at |-> Nil, item |-> Nil]]
    /\ free = SeqOf(FirstSlots)
    /\ open = [t \in Threads |->
                 IF t = first THEN Cardinality(FirstSlots) ELSE 0]
    /\ queue = <<>> /\ sent = {} /\ list = <<>>
    /\ pc = [t \in Threads |-> "wait"]
    /\ state = [t \in Threads |-> "waits"]
    /\ mail = [t \in Threads |-> FALSE]
    /\ todo = [t \in Threads |-> <<>>]
    /\ cur = [t \in Threads |-> Nil]
    /\ fills = [t \in Threads |-> 0]
    /\ tries = [t \in Threads |-> 0]

(* The kernel ****************************************************************)

Deliver(item) ==
  IF free # <<>>
  THEN /\ slot' = [slot EXCEPT ![Head(free)].st = "ready",
                               ![Head(free)].item = item]
       /\ free' = Tail(free) /\ UNCHANGED queue
  ELSE queue' = Append(queue, item) /\ UNCHANGED <<slot, free>>

Send(p) ==
  /\ p \notin sent /\ sent' = sent \cup {p} /\ Deliver(p)
  /\ UNCHANGED <<pc, state, open, mail, todo, cur, fills, tries, list>>

(* A thread ******************************************************************)

\* It takes what has come to its ring. A no-op that it asked for it holds, if a
\* slot is left; any other it answers.
Take(t) ==
  LET ready == In(t, "ready")
      noops == {s \in ready : slot[s].item = NoOp}
      real == ready \ noops
      n == IF Own(t) = {} THEN 0
           ELSE Min(Min(Cardinality(noops), fills[t]), Cardinality(Own(t)) - 1)
      hold == Pick(noops, n)
  IN /\ slot' = [s \in Slots |->
           IF s \in hold THEN [st |-> "held", at |-> Cpu, item |-> NoOp]
           ELSE IF s \in noops THEN [slot[s] EXCEPT !.st = "answered"]
           ELSE IF s \in real THEN [slot[s] EXCEPT !.st = "arrived"]
           ELSE slot[s]]
     /\ todo' = [todo EXCEPT ![t] = @ \o SeqOf(real)]
     /\ fills' = [fills EXCEPT ![t] = @ - n]

Wake(t) ==
  /\ pc[t] = "wait"
  /\ mail[t] \/ In(t, "ready") # {} \/ In(t, "done") # {}
  /\ Take(t)
  /\ mail' = [mail EXCEPT ![t] = FALSE]
  /\ pc' = [pc EXCEPT ![t] = "mark"]
  /\ UNCHANGED <<free, queue, sent, state, open, cur, tries, list>>

\* Under the lock.
Mark(t) ==
  /\ pc[t] = "mark"
  /\ state' = [state EXCEPT ![t] = "runs"]
  /\ slot' = Put(In(t, "done"), "answered", t)
  /\ pc' = [pc EXCEPT ![t] = "run"]
  /\ UNCHANGED <<free, queue, sent, open, mail, todo, cur, fills, tries, list>>

\* Under the lock. What this thread has goes on the list; it claims one request.
Claim(t) ==
  /\ pc[t] = "run"
  /\ LET all == list \o todo[t]
         mine == In(t, "arrived") \cup In(t, "answered")
     IN /\ all # <<>>
        /\ slot' = [s \in Slots |->
             IF s = Head(all) THEN [slot[s] EXCEPT !.at = t, !.st = "serving"]
             ELSE IF s \in mine THEN [slot[s] EXCEPT !.at = Cpu] ELSE slot[s]]
        /\ list' = Tail(all)
        /\ cur' = [cur EXCEPT ![t] = Head(all)]
        /\ open' = [open EXCEPT ![t] =
                      Cardinality((Own(t) \ mine) \ Started(t)) + 1]
  /\ todo' = [todo EXCEPT ![t] = <<>>]
  /\ pc' = [pc EXCEPT ![t] = "serve"]
  /\ UNCHANGED <<free, queue, sent, state, mail, fills, tries>>

Quick(t) ==
  /\ pc[t] = "serve"
  /\ slot' = Put({cur[t]}, "answered", t)
  /\ cur' = [cur EXCEPT ![t] = Nil]
  /\ pc' = [pc EXCEPT ![t] = "run"]
  /\ UNCHANGED <<free, queue, sent, state, open, mail, todo, fills, tries,
                 list>>

\* The request reaches co::Blocking.
Blocking(t) ==
  /\ pc[t] = "serve" /\ slot[cur[t]].item \in Blockers
  /\ pc' = [pc EXCEPT ![t] = "begin"]
  /\ UNCHANGED <<slot, free, queue, sent, state, open, mail, todo, cur, fills,
                 tries, list>>

\* The shared pool makes the call. It has a thread for each.
Pool(t) ==
  /\ slot' = Put({cur[t]}, "pooled", t)
  /\ cur' = [cur EXCEPT ![t] = Nil]
  /\ pc' = [pc EXCEPT ![t] = "run"]

NoneFree(t) == \A o \in Threads \ {t} : state[o] = "calls"

\* Under the lock. It says that it calls only once its slots are filled: until
\* then others may count on them (NeedsSlot).
Begin(t) ==
  /\ pc[t] = "begin"
  /\ IF Started(t) # {} \/ NoneFree(t)
     THEN Pool(t) /\ UNCHANGED tries
     ELSE /\ tries' = [tries EXCEPT ![t] = 0]
          /\ pc' = [pc EXCEPT ![t] =
                      IF Mistake = "do not fill" THEN "give" ELSE "fill"]
          /\ UNCHANGED <<slot, cur>>
  /\ UNCHANGED <<free, queue, sent, state, open, mail, todo, fills, list>>

\* One no-op after another, for the kernel may give it to a slot of another
\* thread, and a program may take the slot first.
Fill(t) ==
  /\ pc[t] = "fill"
  /\ IF In(t, "ready") # {}
     THEN Take(t) /\ UNCHANGED <<free, queue, pc, tries>>
     ELSE IF In(t, "empty") # {} /\ tries[t] < MostTries
     THEN /\ Deliver(NoOp)
          /\ fills' = [fills EXCEPT ![t] = @ + 1]
          /\ tries' = [tries EXCEPT ![t] = @ + 1]
          /\ UNCHANGED <<pc, todo>>
     ELSE /\ pc' = [pc EXCEPT ![t] = "give"]
          \* One that comes later is answered at once.
          /\ fills' = [fills EXCEPT ![t] = 0]
          /\ UNCHANGED <<slot, free, queue, todo, tries>>
  /\ UNCHANGED <<sent, state, open, mail, cur, list>>

\* Whom to wake now that `calls` are in a call: nobody if a thread runs, for it
\* looks at the list before it waits.
WakeOne(t) ==
  IF \/ \E o \in Threads \ {t} : state[o] = "runs"
     \/ Mistake = "wake nobody"
  THEN /\ state' = [state EXCEPT ![t] = "calls"] /\ mail' = mail
  ELSE \E o \in Threads \ {t} :
         /\ state[o] = "waits"
         /\ state' = [state EXCEPT ![o] = "runs", ![t] = "calls"]
         /\ mail' = [mail EXCEPT ![o] = TRUE]

\* Under the lock.
Give(t) ==
  /\ pc[t] = "give"
  /\ LET mine == In(t, "arrived") \cup In(t, "answered")
         others == \E o \in Threads \ {t} : state[o] # "calls" /\ open[o] > 0
         \* Another thread may count on this one to look at the list.
         left == Given # {} /\ Mistake # "forget what is on the list"
     IN IF \/ /\ In(t, "empty") # {} \/ In(t, "ready") # {}
              /\ Mistake # "do not fill"
           \/ NoneFree(t)
        THEN /\ Pool(t) /\ state' = [state EXCEPT ![t] = "runs"]
             /\ UNCHANGED <<open, mail, todo, list>>
        ELSE IF mine = {} /\ (others \/ Mistake = "answer no no-op") /\ ~left
        THEN /\ pc' = [pc EXCEPT ![t] = "call"]
             /\ open' = [open EXCEPT ![t] = Cardinality(Own(t))]
             /\ state' = [state EXCEPT ![t] = "calls"]
             /\ UNCHANGED <<slot, cur, mail, todo, list>>
        ELSE IF mine = {} /\ ~others /\ ~left /\ Held = {}
        THEN /\ Pool(t) /\ state' = [state EXCEPT ![t] = "runs"]
             /\ UNCHANGED <<open, mail, todo, list>>
        ELSE LET lent == IF mine = {} /\ ~left THEN Pick(Held, 1) ELSE {}
             IN /\ slot' = [s \in Slots |->
                     IF s \in mine THEN [slot[s] EXCEPT !.at = Cpu]
                     ELSE IF s \in lent THEN [slot[s] EXCEPT !.st = "answered"]
                     ELSE slot[s]]
                /\ list' = list \o todo[t]
                /\ todo' = [todo EXCEPT ![t] = <<>>]
                /\ open' = [open EXCEPT ![t] = Cardinality(Own(t) \ mine)]
                /\ pc' = [pc EXCEPT ![t] = "call"]
                /\ WakeOne(t)
                /\ UNCHANGED cur
  /\ UNCHANGED <<free, queue, sent, fills, tries>>

\* A call that returns. It need not.
Return(t) ==
  /\ pc[t] = "call"
  /\ slot' = Put({cur[t]}, "answered", t)
  /\ cur' = [cur EXCEPT ![t] = Nil]
  /\ pc' = [pc EXCEPT ![t] = "back"]
  /\ UNCHANGED <<free, queue, sent, state, open, mail, todo, fills, tries,
                 list>>

PoolReturn(s) ==
  /\ slot[s].st = "pooled"
  /\ slot' = [slot EXCEPT ![s].st = "done"]
  /\ UNCHANGED <<free, queue, sent, pc, state, open, mail, todo, cur, fills,
                 tries, list>>

\* Under the lock. It takes nothing back: it claims next.
Back(t) ==
  /\ pc[t] = "back"
  /\ state' = [state EXCEPT ![t] = "runs"]
  /\ pc' = [pc EXCEPT ![t] = "run"]
  /\ UNCHANGED <<slot, free, queue, sent, open, mail, todo, cur, fills, tries,
                 list>>

\* No request is left. Under the lock: it takes the replies of all, or leaves
\* its own to a thread that runs, and waits.
End(t) ==
  /\ pc[t] = "run" /\ todo[t] = <<>>
  /\ list = <<>> \/ Mistake = "wait without a look at the list"
  /\ LET replies == In(t, "answered") \cup In(Cpu, "answered")
         left == /\ replies # {}
                 /\ \/ \E o \in Threads \ {t} : state[o] = "runs"
                    \/ Mistake = "leave replies to nobody"
                 /\ Started(t) = {}
         at == IF left THEN Cpu ELSE t
         own == (Own(t) \ replies) \cup (IF left THEN {} ELSE replies)
     IN /\ slot' = Put(replies, "answered", at)
        /\ open' = [open EXCEPT ![t] = Cardinality(own \ Started(t))]
  /\ state' = [state EXCEPT ![t] = "waits"]
  /\ pc' = [pc EXCEPT ![t] = "commit"]
  /\ UNCHANGED <<free, queue, sent, mail, todo, cur, fills, tries, list>>

\* It sends its replies, and waits. If each slot that it has waits for the pool
\* and no other thread has one, it gets one more first. Under the lock.
NeedsSlot(t) ==
  /\ pc[t] = "commit" /\ Own(t) = Started(t) /\ Started(t) # {}
  /\ \A o \in Threads \ {t} : state[o] = "calls" \/ open[o] = 0
Unmade == {s \in Slots : slot[s].st = "none"}
Commit(t) ==
  /\ pc[t] = "commit"
  /\ ~(NeedsSlot(t) /\ Held = {} /\ Unmade = {})
  /\ IF NeedsSlot(t)
     THEN IF Held # {}
          THEN /\ slot' = Put(Pick(Held, 1), "answered", t)
               /\ UNCHANGED <<free, queue, sent, pc>>
          ELSE \* A new one. The kernel gives it nothing that waits already, so
               \* a no-op follows, whose reply does.
               LET new == CHOOSE s \in Unmade : TRUE
               IN /\ slot' = [slot EXCEPT ![new] =
                        [st |-> "ready", at |-> t, item |-> NoOp]]
                  /\ UNCHANGED <<free, queue, sent, pc>>
     ELSE IF In(t, "answered") # {}
     THEN LET s == CHOOSE x \in In(t, "answered") : TRUE
          IN /\ sent' = sent \ {slot[s].item}
             /\ UNCHANGED pc
             /\ IF queue # <<>>
                THEN /\ slot' = [slot EXCEPT ![s].st = "ready",
                                             ![s].item = Head(queue)]
                     /\ queue' = Tail(queue) /\ UNCHANGED free
                ELSE /\ slot' = [slot EXCEPT ![s].st = "empty",
                                             ![s].item = Nil]
                     /\ free' = <<s>> \o free /\ UNCHANGED queue
     ELSE /\ pc' = [pc EXCEPT ![t] = "wait"]
          /\ UNCHANGED <<slot, free, queue, sent>>
  /\ UNCHANGED <<state, open, mail, todo, cur, fills, tries, list>>

Step(t) == \/ Wake(t) \/ Mark(t) \/ Claim(t) \/ Quick(t) \/ Blocking(t)
           \/ Begin(t) \/ Fill(t) \/ Give(t) \/ Back(t) \/ End(t) \/ Commit(t)
Next == \/ \E p \in Programs : Send(p)
        \/ \E t \in Threads : Step(t) \/ Return(t)
        \/ \E s \in Slots : PoolReturn(s)
\* No fairness for Return, PoolReturn and Send.
Spec == Init /\ [][Next]_vars /\ \A t \in Threads : WF_vars(Step(t))

(* What has to hold **********************************************************)

\* A thread in a call has nothing but the request of that call, and nothing can
\* come to it.
NothingHeldUp == \A t \in Threads : pc[t] = "call" => Own(t) = {cur[t]}

\* One thread of the CPU is always free.
OneIsFree == \E t \in Threads : pc[t] # "call"

\* Each request that is not answered is in one place, and no other is.
Places(p) == Cardinality({s \in Slots : slot[s].item = p
                            /\ slot[s].st \notin {"empty", "none"}})
             + Cardinality({i \in DOMAIN queue : queue[i] = p})
NoneLost == \A p \in Programs : Places(p) = IF p \in sent THEN 1 ELSE 0

\* What is given to any thread is seen: one runs that will look, or is about to
\* give and so wakes one.
GivenIsSeen == Given # {} => \E t \in Threads :
                 state[t] = "runs" \/ pc[t] \in {"fill", "give"}

\* The slots do not grow without end: the configuration has enough of them.
EnoughSlots == \A t \in Threads : NeedsSlot(t) => Held # {} \/ Unmade # {}

\* The lists have what the slots say.
ListsAgree ==
  /\ {list[i] : i \in DOMAIN list} = In(Cpu, "arrived")
  /\ \A t \in Threads : {todo[t][i] : i \in DOMAIN todo[t]} = In(t, "arrived")

\* A request that has started stays with its thread until it is answered.
StartedStays == [][\A s \in Slots :
    slot[s].st \in {"serving", "pooled", "done"}
      => slot'[s].at = slot[s].at]_vars

\* No request waits without end but one whose own call does.
InCall(p) == \E s \in Slots : slot[s].item = p
               /\ \/ slot[s].st = "pooled"
                  \/ slot[s].st = "serving" /\ pc[slot[s].at] = "call"
Waits(p) == p \in sent /\ ~InCall(p)
Served == \A p \in Programs : Waits(p) ~> ~Waits(p)
=============================================================================

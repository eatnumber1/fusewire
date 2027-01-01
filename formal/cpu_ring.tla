\* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
------------------------------ MODULE cpu_ring ------------------------------
(* The ring threads of one CPU, which make calls that may block themselves.  *)
(* README.md says what is modelled and what is not.                          *)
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
(*                                                                           *)
(* Messages of /dev/fuse come beside the ring: forgets and interrupts.  Each *)
(* thread that waits polls for them, and the kernel wakes one.  A thread     *)
(* that is about to call withdraws its poll.  If it was woken already it     *)
(* leaves the reading on the list, as it does a request.                     *)
(*                                                                           *)
(* With zero copy the kernel puts the pages of a request into the table of   *)
(* the ring that it comes to, and takes them out of the table of the ring    *)
(* that the reply comes from (fs/fuse/dev_uring.c:zero_copy_unregister,      *)
(* Linux v7.3).  So the thread that it comes to serves it and answers it.    *)
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS Threads, Slots, Programs,
          FirstSlots,  \* Those that the CPU has from the start.
          Blockers,    \* The programs whose requests may block.
          Waiters,     \* Those whose requests wait until a signal, as for a
                       \* lock that nobody gives up.
          Zero,        \* Those whose requests have their data in pages.
          Device,      \* Whether messages come on /dev/fuse.
          MayEnd,      \* Whether the connection may end.
          Late,        \* Whether all but one thread may come late, or never.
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
  list,   \* The requests that have not started and are given to any thread.
  dev,    \* The messages that nobody has read: a forget, or whom to interrupt.
  poll,   \* Of each thread: its poll of the device is armed, fired or off. With
          \* a mistake also taken: fired, and no wake for the thread any more.
  unread, \* On the list: that somebody has to read the device.
  cut,    \* The slots whose request is interrupted.
  ended,  \* Whether the connection has ended.
  known,  \* Whether a thread has seen that, and told the others.
  passed  \* Whether replies on the list were left there for another to send.

vars == <<slot, free, queue, sent, pc, state, open, mail, todo, cur, fills,
          tries, list, dev, poll, unread, cut, ended, known,
          passed>>
beside == <<dev, poll, unread, cut, ended, known>>

NoOp == "no-op"
Nil == "nil"
Cpu == "cpu"
MostTries == Cardinality(Slots) + 1

Own(t) == {s \in Slots : slot[s].at = t}
In(t, st) == {s \in Own(t) : slot[s].st = st}
Held == In(Cpu, "held")
Given == In(Cpu, "arrived") \cup In(Cpu, "answered")
Started(t) == In(t, "pooled") \cup In(t, "done") \cup In(t, "waiting")
Pages(set) == {s \in set : slot[s].item \in Zero}
\* What a thread may give to the others of these of its slots.
Shared(set) == IF Mistake = "give pages away" THEN set ELSE set \ Pages(set)
Forget == "forget"
RECURSIVE SeqOf(_)
SeqOf(set) == IF set = {} THEN <<>>
              ELSE LET s == CHOOSE x \in set : TRUE IN <<s>> \o SeqOf(set \ {s})
Pick(set, n) == CHOOSE x \in SUBSET set : Cardinality(x) = n
Min(a, b) == IF a < b THEN a ELSE b
Put(set, st, at) == [s \in Slots |->
    IF s \in set THEN [slot[s] EXCEPT !.st = st, !.at = at] ELSE slot[s]]

\* A thread that waits polls the device, for messages and for the end.
Polls == Device \/ MayEnd

\* A queue starts with one thread.  The others join it later, and not one that
\* the system refuses: its absence looks like a call.
Init ==
  \E first \in Threads : \E there \in SUBSET Threads :
    /\ IF Late THEN first \in there ELSE there = Threads
    /\ slot = [s \in Slots |-> IF s \in FirstSlots
                 THEN [st |-> "empty", at |-> first, item |-> Nil]
                 ELSE [st |-> "none", at |-> Nil, item |-> Nil]]
    /\ free = SeqOf(FirstSlots)
    /\ open = [t \in Threads |->
                 IF t = first THEN Cardinality(FirstSlots) ELSE 0]
    /\ queue = <<>> /\ sent = {} /\ list = <<>>
    /\ pc = [t \in Threads |-> IF t \in there THEN "wait" ELSE "absent"]
    /\ state = [t \in Threads |-> IF t \in there THEN "waits" ELSE "calls"]
    /\ mail = [t \in Threads |-> FALSE]
    /\ todo = [t \in Threads |-> <<>>]
    /\ cur = [t \in Threads |-> Nil]
    /\ fills = [t \in Threads |-> 0]
    /\ tries = [t \in Threads |-> 0]
    /\ dev = {} /\ unread = FALSE /\ cut = {} /\ ended = FALSE
    /\ known = FALSE
    /\ passed = FALSE
    /\ poll = [t \in Threads |->
                 IF Polls /\ t \in there THEN "armed" ELSE "off"]

(* The kernel ****************************************************************)

Deliver(item) ==
  IF free # <<>>
  THEN /\ slot' = [slot EXCEPT ![Head(free)].st = "ready",
                               ![Head(free)].item = item]
       /\ free' = Tail(free) /\ UNCHANGED queue
  ELSE queue' = Append(queue, item) /\ UNCHANGED <<slot, free>>

Send(p) ==
  /\ ~ended /\ p \notin sent /\ sent' = sent \cup {p} /\ Deliver(p)
  /\ UNCHANGED <<pc, state, open, mail, todo, cur, fills, tries, list>>

\* A message comes. The kernel wakes one of those that poll.
Message(m) ==
  /\ Device /\ ~ended /\ m \notin dev /\ dev' = dev \cup {m}
  /\ IF \E t \in Threads : poll[t] = "armed"
     THEN \E t \in Threads : /\ poll[t] = "armed"
                            /\ poll' = [poll EXCEPT ![t] = "fired"]
     ELSE UNCHANGED poll
  /\ UNCHANGED <<slot, free, queue, sent, pc, state, open, mail, todo, cur,
                 fills, tries, list, unread, cut, ended, known, passed>>

\* A signal for a program. The kernel tells the server once a slot has the
\* request. One whose request does not wait is left out, as it changes nothing.
Signal(p) ==
  /\ p \in Waiters
  /\ \E s \in Slots \ cut : slot[s].item = p /\ slot[s].st # "answered"
  /\ Message(p)

\* The end. Each empty slot comes back and each poll fires, and the programs get
\* an error.
Abort ==
  /\ MayEnd /\ ~ended /\ ended' = TRUE
  /\ slot' = [s \in Slots |-> IF slot[s].st = "empty"
                 THEN [slot[s] EXCEPT !.st = "gone", !.at = Nil]
                 ELSE slot[s]]
  /\ free' = <<>> /\ queue' = <<>> /\ sent' = {} /\ dev' = {}
  /\ poll' = [t \in Threads |-> IF poll[t] = "armed" THEN "fired" ELSE poll[t]]
  /\ UNCHANGED <<pc, state, open, mail, todo, cur, fills, tries, list, unread,
                 cut, known, passed>>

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
  /\ mail[t] \/ In(t, "ready") # {} \/ In(t, "done") # {} \/ poll[t] = "fired"
  /\ Take(t)
  /\ mail' = [mail EXCEPT ![t] = FALSE]
  /\ pc' = [pc EXCEPT ![t] = "mark"]
  /\ UNCHANGED <<free, queue, sent, state, open, cur, tries, list>>

NoneFree(t) == \A o \in Threads \ {t} : state[o] = "calls"

Join(t) ==
  /\ pc[t] = "absent" /\ pc' = [pc EXCEPT ![t] = "mark"]
  /\ UNCHANGED <<slot, free, queue, sent, state, open, mail, todo, cur, fills,
                 tries, list>>

\* A request whose answer has come goes on, as the thread handles its ring, and
\* comes to another call. If the pool had to make that one, it would only be as
\* if the first took longer.
Again(t) ==
  /\ pc[t] = "mark" /\ Cardinality(Started(t)) = 1 /\ ~NoneFree(t)
  /\ \E s \in In(t, "done") :
       /\ slot' = Put({s}, "serving", t)
       /\ cur' = [cur EXCEPT ![t] = s]
  /\ pc' = [pc EXCEPT ![t] = "begin"]
  /\ UNCHANGED <<free, queue, sent, state, open, mail, todo, fills, tries,
                 list>>

\* A turn begins, under the lock. If it was woken for messages, or somebody left
\* the reading of them, it reads all there are, once a turn: with messages that
\* keep coming it would else never send its replies. It tells each thread if it
\* finds that the connection has ended. It marks the requests that they
\* interrupt, also those that have not started, and tells the thread of one that
\* has. What waited and is interrupted, or meets the end, ends.
Mark(t) ==
  /\ pc[t] \in {"mark", "turn"}
  /\ known' = (known \/ (ended /\ (poll[t] = "fired" \/ unread)))
  /\ LET reads == poll[t] \in {"fired", "taken"} \/ unread
         hit == {s \in Slots : /\ reads /\ slot[s].item \in dev \cap Programs
                   /\ slot[s].st # "answered"
                   /\ \/ Mistake # "interrupt only what has started"
                      \/ slot[s].st \in {"serving", "pooled", "waiting"}}
         told == IF Mistake = "tell no thread of an interrupt" THEN {}
                 ELSE {slot[s].at : s \in {x \in hit :
                         slot[x].st \in {"serving", "waiting"}}}
         ends == {s \in In(t, "waiting") : s \in cut \/ known'}
     IN /\ slot' = Put(In(t, "done") \cup ends, "answered", t)
        /\ cut' = cut \cup hit
        /\ mail' = [o \in Threads |-> mail[o] \/ o \in told
                       \/ /\ known' /\ ~known /\ o # t
                          /\ Mistake # "tell no thread of the end"]
        /\ dev' = IF reads THEN {} ELSE dev
  /\ unread' = FALSE
  /\ poll' = [poll EXCEPT ![t] =
       IF Mistake = "sleep without a poll" /\ ~known' THEN "armed"
       ELSE IF @ \in {"fired", "taken"} THEN "off" ELSE @]
  /\ state' = [state EXCEPT ![t] = "runs"]
  /\ pc' = [pc EXCEPT ![t] = "run"]
  /\ UNCHANGED <<free, queue, sent, open, todo, cur, fills, tries, list, ended,
                 passed>>

\* It starts what has its data in pages first, and gives none of it.
ClaimPages(t) ==
  /\ pc[t] = "run"
  /\ LET own == In(t, "arrived") \ Shared(In(t, "arrived"))
         s == CHOOSE x \in own : TRUE
         rest == SelectSeq(todo[t], LAMBDA x : x # s)
     IN /\ own # {}
        /\ slot' = Put({s}, "serving", t)
        /\ cur' = [cur EXCEPT ![t] = s]
        /\ todo' = [todo EXCEPT ![t] = rest]
  /\ pc' = [pc EXCEPT ![t] = "serve"]
  /\ UNCHANGED <<free, queue, sent, state, open, mail, fills, tries, list>>

\* Under the lock. What this thread has goes on the list; it claims one request.
Claim(t) ==
  /\ pc[t] = "run"
  /\ In(t, "arrived") = Shared(In(t, "arrived"))
  /\ LET all == list \o todo[t]
         mine == Shared(In(t, "arrived") \cup In(t, "answered"))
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

WaitsFor(t) == slot[cur[t]].item \in Waiters /\ cur[t] \notin cut /\ ~known
Quick(t) ==
  /\ pc[t] = "serve"
  /\ slot' = Put({cur[t]}, IF WaitsFor(t) THEN "waiting" ELSE "answered", t)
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

\* The shared pool makes the call. It has a thread for each. After Again the
\* turn has yet to begin, and does before the thread runs its ring again.
Pool(t) ==
  /\ slot' = Put({cur[t]}, "pooled", t)
  /\ cur' = [cur EXCEPT ![t] = Nil]
  /\ pc' = [pc EXCEPT ![t] = IF state'[t] = "runs" THEN "run" ELSE "turn"]

\* Under the lock. It says that it calls only once its slots are filled: until
\* then others may count on them (NeedsSlot).
Begin(t) ==
  /\ pc[t] = "begin"
  /\ IF Started(t) # {} \/ NoneFree(t)
     THEN UNCHANGED <<state, tries>> /\ Pool(t)
     ELSE /\ UNCHANGED state
          /\ tries' = [tries EXCEPT ![t] = 0]
          /\ pc' = [pc EXCEPT ![t] =
                      IF Mistake = "do not fill" THEN "give" ELSE "fill"]
          /\ UNCHANGED <<slot, cur>>
  /\ UNCHANGED <<free, queue, sent, open, mail, todo, fills, list>>

\* The kernel may give a no-op to a slot of another thread, and a program may
\* take the slot first. So the thread asks again, in turns or for several.
Fill(t) ==
  /\ pc[t] = "fill"
  /\ \/ /\ In(t, "ready") # {}
        /\ Take(t) /\ UNCHANGED <<free, queue, pc, tries>>
     \/ /\ In(t, "empty") # {} /\ tries[t] < MostTries
        /\ Deliver(NoOp)
        /\ fills' = [fills EXCEPT ![t] = @ + 1]
        /\ tries' = [tries EXCEPT ![t] = @ + 1]
        /\ UNCHANGED <<pc, todo>>
     \/ /\ In(t, "ready") = {}
        /\ In(t, "answered") = Shared(In(t, "answered"))
        /\ In(t, "empty") = {} \/ tries[t] = MostTries
        /\ poll[t] # "armed" \/ Mistake = "poll during a call"
        /\ pc' = [pc EXCEPT ![t] = "give"]
        \* One that comes later is answered at once.
        /\ fills' = [fills EXCEPT ![t] = 0]
        /\ UNCHANGED <<slot, free, queue, todo, tries>>
  /\ UNCHANGED <<sent, state, open, mail, cur, list, beside, passed>>

\* The reply that the thread sends: the slot gets what waits, or is empty.
Sends(t, s) ==
  /\ sent' = sent \ {slot[s].item}
  /\ IF ended
     THEN /\ slot' = [slot EXCEPT ![s].st = "gone", ![s].at = Nil,
                                  ![s].item = Nil]
          /\ UNCHANGED <<free, queue>>
     ELSE IF queue # <<>>
     THEN /\ slot' = [slot EXCEPT ![s].st = "ready", ![s].item = Head(queue)]
          /\ queue' = Tail(queue) /\ UNCHANGED free
     ELSE /\ slot' = [slot EXCEPT ![s].st = "empty", ![s].item = Nil]
          /\ free' = <<s>> \o free /\ UNCHANGED queue
Answers(now) ==
  LET names == {slot[s].item : s \in now}
  IN /\ cut' = cut \ now
     /\ dev' = IF Mistake = "keep the interrupt of an answered request"
               THEN dev
               ELSE (dev \ names)
                 \cup (IF dev \cap names # {} THEN {Forget} ELSE {})

\* It can leave no reply to a request with pages to another thread, so it sends
\* those as it fills its slots.
SendPages(t) ==
  /\ pc[t] = "fill"
  /\ LET own == In(t, "answered") \ Shared(In(t, "answered"))
         s == CHOOSE x \in own : TRUE
     IN own # {} /\ Sends(t, s) /\ Answers({s})
  /\ UNCHANGED <<pc, state, open, mail, todo, cur, fills, tries, list, poll,
                 unread, ended, known, passed>>

\* Meanwhile it cancels its poll. The kernel may say "cancelled" of one that a
\* message has fired already (io_uring/poll.c:io_poll_check_events, Linux
\* v6.18), and has woken no other then. So the thread looks whether there is a
\* message.
Withdraw(t) ==
  /\ pc[t] = "fill" /\ poll[t] # "off" /\ Mistake # "poll during a call"
  /\ poll' = [poll EXCEPT ![t] =
       IF (dev # {} \/ ended) /\ Mistake # "trust a cancelled poll"
       THEN "fired" ELSE "off"]
  /\ UNCHANGED <<slot, free, queue, sent, pc, state, open, mail, todo, cur,
                 fills, tries, list, dev, unread, cut, ended, known, passed>>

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
  /\ LET all == In(t, "arrived") \cup In(t, "answered")
         mine == Shared(all)
         others == \E o \in Threads \ {t} : state[o] # "calls" /\ open[o] > 0
         \* Another thread may count on this one to look at the list.
         woken == poll[t] = "fired" /\ Mistake # "keep a message to itself"
         reading == unread \/ woken
         \* A slot comes with each of these, but none with a message.
         left == \/ Given # {} /\ Mistake # "forget what is on the list"
                 \/ reading /\ Mistake = "take a message for a slot"
     IN
     /\ IF all # mine /\ Mistake # "call with a request in pages"
        THEN \* It has to serve what has pages, and does not ask the others.
             /\ UNCHANGED state /\ Pool(t)
             /\ UNCHANGED <<open, mail, todo, list>>
        ELSE IF
           \/ /\ In(t, "empty") # {} \/ In(t, "ready") # {}
              /\ Mistake # "do not fill"
           \/ NoneFree(t)
        THEN /\ state' = [state EXCEPT ![t] = "runs"] /\ Pool(t)
             /\ UNCHANGED <<open, mail, todo, list>>
        ELSE IF mine = {} /\ (others \/ Mistake = "answer no no-op")
                /\ ~left /\ ~reading
        THEN /\ pc' = [pc EXCEPT ![t] = "call"]
             /\ open' = [open EXCEPT ![t] = Cardinality(Own(t))]
             /\ state' = [state EXCEPT ![t] = "calls"]
             /\ UNCHANGED <<slot, cur, mail, todo, list>>
        ELSE IF mine = {} /\ ~others /\ ~left /\ Held = {}
        THEN /\ state' = [state EXCEPT ![t] = "runs"] /\ Pool(t)
             /\ UNCHANGED <<open, mail, todo, list>>
        ELSE LET lent == IF mine = {} /\ ~left /\ ~others THEN Pick(Held, 1)
                         ELSE {}
             IN /\ slot' = [s \in Slots |->
                     IF s \in mine THEN [slot[s] EXCEPT !.at = Cpu]
                     ELSE IF s \in lent THEN [slot[s] EXCEPT !.st = "answered"]
                     ELSE slot[s]]
                /\ list' = list \o SelectSeq(todo[t], LAMBDA x : x \in mine)
                /\ todo' = [todo EXCEPT ![t] =
                              SelectSeq(@, LAMBDA x : x \notin mine)]
                /\ open' = [open EXCEPT ![t] = Cardinality(Own(t) \ mine)]
                /\ pc' = [pc EXCEPT ![t] = "call"]
                /\ WakeOne(t)
                /\ UNCHANGED cur
     /\ unread' = (unread \/ (woken /\ pc'[t] = "call"))
     /\ poll' = [poll EXCEPT ![t] =
                   IF pc'[t] = "call" /\ @ = "fired" THEN "off" ELSE @]
     /\ UNCHANGED <<dev, cut, ended, known, passed>>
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

\* Under the lock. It takes nothing back: it claims next, or begins its turn
\* after Again.
Back(t) ==
  /\ pc[t] = "back"
  /\ state' = [state EXCEPT ![t] = "runs"]
  /\ \E next \in {"run", "mark"} : pc' = [pc EXCEPT ![t] = next]
  /\ UNCHANGED <<slot, free, queue, sent, open, mail, todo, cur, fills, tries,
                 list>>

\* No request is left. Under the lock: it takes the replies of all, or leaves
\* them to a thread that runs, and waits. Each is left once at most: with
\* messages that keep coming, two threads might leave it to each other for ever.
End(t) ==
  /\ pc[t] = "run" /\ todo[t] = <<>>
  /\ list = <<>> \/ Mistake = "wait without a look at the list"
  /\ ~unread \/ Mistake # "read on before the replies"
  /\ LET replies == Shared(In(t, "answered")) \cup In(Cpu, "answered")
         left == /\ replies # {}
                 /\ \/ \E o \in Threads \ {t} : state[o] = "runs"
                    \/ Mistake = "leave replies to nobody"
                 /\ Started(t) = {}
                 /\ ~passed \/ Mistake = "leave replies again and again"
         at == IF left THEN Cpu ELSE t
         own == (Own(t) \ replies) \cup (IF left THEN {} ELSE replies)
     IN /\ slot' = Put(replies, "answered", at)
        /\ passed' = left
        \* It wakes itself for what is to be read, once it has sent, and so
        \* runs still.
        /\ mail' = [mail EXCEPT ![t] = @ \/
             (unread /\ Mistake # "do not wake itself to read")]
        /\ open' = [open EXCEPT ![t] = Cardinality(own \ Started(t))]
  /\ state' = [state EXCEPT ![t] = IF unread THEN "runs" ELSE "waits"]
  /\ pc' = [pc EXCEPT ![t] = "commit"]
  /\ UNCHANGED <<free, queue, sent, todo, cur, fills, tries, list, dev, poll,
                 unread, cut, ended, known>>

\* A mistake: it reads on, and its replies wait for that.
ReadOn(t) ==
  /\ Mistake = "read on before the replies"
  /\ pc[t] = "run" /\ todo[t] = <<>> /\ list = <<>> /\ unread
  /\ pc' = [pc EXCEPT ![t] = "mark"]
  /\ UNCHANGED <<slot, free, queue, sent, state, open, mail, todo, cur, fills,
                 tries, list, dev, poll, unread, cut, ended, known, passed>>

\* After the end it stops, and does not wait, once nothing of its own has begun
\* and nobody has woken it for the list. Under the lock: who puts something
\* there later finds it gone, and has the pool make its call. A no-op that is
\* held then is never answered: the kernel has given its request up and sends
\* nothing for its slot any more, so nobody waits for it.
Stop(t) ==
  /\ known /\ pc[t] = "wait" /\ Started(t) = {} /\ In(t, "ready") = {}
  /\ ~mail[t] \/ Mistake = "stop though woken"
  /\ Held = {} \/ Mistake # "wait for the no-ops at the end"
  /\ pc' = [pc EXCEPT ![t] = "stopped"]
  /\ state' = [state EXCEPT ![t] = "calls"]
  /\ open' = [open EXCEPT ![t] = 0]
  /\ UNCHANGED <<slot, free, queue, sent, mail, todo, cur, fills, tries, list>>

\* It sends its replies, and waits. If each slot that it has waits for the pool
\* and no other thread has one, it gets one more first. Under the lock.
NeedsSlot(t) ==
  /\ ~ended /\ pc[t] = "commit" /\ Own(t) = Started(t) /\ Started(t) # {}
  /\ \A o \in Threads \ {t} : state[o] = "calls" \/ open[o] = 0
Unmade == {s \in Slots : slot[s].st = "none"}
Commit(t) ==
  /\ pc[t] = "commit"
  /\ ~(NeedsSlot(t) /\ Held = {} /\ Unmade = {})
  /\ IF NeedsSlot(t)
     THEN IF Held # {}
          THEN /\ slot' = Put(Pick(Held, 1), "answered", t)
               /\ UNCHANGED <<free, queue, sent, open, pc>>
          ELSE \* A new one. The kernel gives it nothing that waits already, so
               \* a no-op follows, whose reply does.
               LET new == CHOOSE s \in Unmade : TRUE
               IN /\ slot' = [slot EXCEPT ![new] =
                        [st |-> "ready", at |-> t, item |-> NoOp]]
                  /\ open' = [open EXCEPT ![t] = 1]
                  /\ UNCHANGED <<free, queue, sent, pc>>
     ELSE IF In(t, "answered") # {}
     THEN LET s == CHOOSE x \in In(t, "answered") : TRUE
          IN /\ UNCHANGED <<open, pc>>
             /\ IF ~ended /\ queue # <<>>
                THEN \* What waited for a slot has the thread answer a no-op
                     \* (Release), for one more. Only the size of the batches
                     \* rests on that, so it may not happen.
                     /\ \E n \in {0, Min(1, Cardinality(Held))} :
                          LET more == Pick(Held, n)
                          IN slot' = [Put(more, "answered", t) EXCEPT
                                        ![s].st = "ready",
                                        ![s].item = Head(queue)]
                     /\ sent' = sent \ {slot[s].item}
                     /\ queue' = Tail(queue) /\ UNCHANGED free
                ELSE Sends(t, s)
     ELSE /\ pc' = [pc EXCEPT ![t] = "wait"]
          /\ UNCHANGED <<slot, free, queue, sent, open>>
  \* An interrupt of a request that is answered does nothing any more. The poll
  \* is armed as it waits, and fires at once if there is something to read.
  \* As it sends replies it looks at its ring, for what waited for a slot. The
  \* look may take there what says that the poll has fired. The thread has to
  \* wake itself then, which is as if the poll had fired later.
  /\ Answers({s \in Slots : /\ slot[s].st = "answered"
                            /\ slot'[s].st # "answered"})
  /\ poll' = [poll EXCEPT ![t] =
       IF pc'[t] = "wait" /\ @ = "off" /\ Polls /\ ~known
          \* With this one it arms it only as a turn begins, and a call of the
          \* turn withdraws it.
          /\ Mistake # "sleep without a poll"
       THEN IF dev # {} \/ ended THEN "fired" ELSE "armed"
       ELSE IF pc'[t] = "commit" /\ @ = "fired"
               /\ Mistake = "sleep on a wake that a look took"
       THEN "taken" ELSE @]
  /\ UNCHANGED <<state, mail, todo, cur, fills, tries, list, unread, ended,
                 known, passed>>

Step(t) ==
  \/ /\ \/ Wake(t) \/ ClaimPages(t) \/ Claim(t) \/ Quick(t) \/ Blocking(t)
        \/ Begin(t) \/ Back(t) \/ Stop(t)
     /\ UNCHANGED <<beside, passed>>
  \/ Mark(t) \/ End(t) \/ ReadOn(t) \/ Fill(t) \/ SendPages(t) \/ Withdraw(t)
  \/ Give(t) \/ Commit(t)
Next == \/ /\ \/ \E p \in Programs : Send(p)
              \/ \E t \in Threads : Return(t)
              \/ \E s \in Slots : PoolReturn(s)
              \/ \E t \in Threads : Join(t) \/ Again(t)
           /\ UNCHANGED <<beside, passed>>
        \/ \E t \in Threads : Step(t)
        \/ Message(Forget) \/ \E p \in Programs : Signal(p)
        \/ Abort
\* No fairness for Return, PoolReturn, Join, Again, Send, messages and the end.
Spec == Init /\ [][Next]_vars /\ \A t \in Threads : WF_vars(Step(t))

(* What has to hold **********************************************************)

\* A thread in a call has nothing but the request of that call, and nothing can
\* come to it.
NothingHeldUp == \A t \in Threads : pc[t] = "call" => Own(t) = {cur[t]}

\* One thread of the CPU is always free.
OneIsFree == \E t \in Threads : pc[t] \notin {"call", "absent"}

\* Each request that is not answered is in one place, and no other is.
Places(p) == Cardinality({s \in Slots : slot[s].item = p
                            /\ slot[s].st \notin {"empty", "none", "gone"}})
             + Cardinality({i \in DOMAIN queue : queue[i] = p})
NoneLost == ended \/ \A p \in Programs : Places(p) = IF p \in sent THEN 1 ELSE 0

\* What is given to any thread is seen: one runs that will look, or is about to
\* give and so wakes one.
GivenIsSeen == Given # {} \/ unread => \E t \in Threads :
                 state[t] = "runs" \/ pc[t] \in {"fill", "give"}

\* The slots do not grow without end: the configuration has enough of them.
EnoughSlots == \A t \in Threads : NeedsSlot(t) => Held # {} \/ Unmade # {}

\* The lists have what the slots say.
ListsAgree ==
  /\ {list[i] : i \in DOMAIN list} = In(Cpu, "arrived")
  /\ \A t \in Threads : {todo[t][i] : i \in DOMAIN todo[t]} = In(t, "arrived")

\* A request that has started stays with its thread until it is answered.
StartedStays == [][\A s \in Slots :
    slot[s].st \in {"serving", "pooled", "done", "waiting"}
      => slot'[s].at = slot[s].at]_vars

\* A request with pages is served and answered by the thread that it came to.
PagesStay == [][\A s \in Pages(Slots) :
    slot'[s].item = slot[s].item => slot'[s].at = slot[s].at]_vars

\* No request waits without end but one whose own call does.
InCall(p) == \E s \in Slots : slot[s].item = p
               /\ \/ slot[s].st = "pooled"
                  \/ slot[s].st = "serving" /\ pc[slot[s].at] = "call"
                  \/ slot[s].st = "waiting" /\ s \notin cut
Waits(p) == p \in sent /\ ~InCall(p)
\* No interrupt outlives its request: it would end the program's next one.
NoStaleInterrupt == dev \cap Programs \subseteq sent
\* Each message is read, and what it interrupts ends, also when no call returns.
DeviceRead == dev # {} ~> dev = {}
IsWaiting(p) == \E s \in Slots : slot[s].item = p /\ slot[s].st = "waiting"
InterruptEnds == \A p \in Programs :
                   p \in dev ~> p \notin sent \/ (InCall(p) /\ ~IsWaiting(p))
\* After the end each thread stops but one whose call goes on.
EndEndsThreads == ended ~> \A t \in Threads :
                    pc[t] \in {"stopped", "call", "absent"} \/ In(t, "pooled") # {}
Served == \A p \in Programs : Waits(p) ~> ~Waits(p)
=============================================================================

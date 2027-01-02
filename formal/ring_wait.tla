\* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
------------------------------ MODULE ring_wait ------------------------------
(* How a request waits for all that was queued before it, on a ring thread   *)
(* that has all queues (RequestServer::AfterQueued).  README.md says what is *)
(* modelled and what not.                                                    *)
(*                                                                           *)
(* The kernel gives a request to an empty slot of its queue, and task work   *)
(* then writes it and its completion, in the order of the requests.  Without *)
(* an empty slot it waits in the queue.  The commit of a reply fetches the   *)
(* oldest that waits, and completes at once, so it passes those whose task   *)
(* work has not run.  The registration of a slot does not look at the queue, *)
(* so a new slot may be empty while requests wait.                           *)
(*                                                                           *)
(* The thread sends a mark through the task work.  Once that is back, all    *)
(* that had a slot before it has come.  And if a slot that was committed is  *)
(* in the kernel then, no older request waits in its queue.  A queue without *)
(* such a slot gets a request of the thread's own (a no-op), whose commit    *)
(* fetches what waits, and then there is another mark.                       *)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
  Requests,
  Queues,
  Waiters,      \* Those requests that are to come after all before them.
  Stuck,        \* Those that are never answered: they may wait for a waiter.
  FirstSlots,   \* How many slots each queue has at first.
  MaxSlots,     \* How many it can have.
  LastQueue,    \* The queue that gets its second slot once requests may come,
                \* in a set, or {}.
  MayEnd,       \* Whether the connection may end.
  Mistake       \* What the thread does wrong, or "none".

ASSUME Waiters \subseteq Requests /\ Stuck \subseteq Requests \ Waiters

NoOp == "no-op"
Mark == "mark"

VARIABLES
  queueOf,      \* Each request's.
  queued,       \* The requests that programs have made, the first one first.
  waiting,      \* Of each queue, what waits for a slot: requests and no-ops.
  old,          \* Of each queue, how many empty slots were committed.
  new,          \* And how many were registered since there were requests.
  work,         \* The task work that has not run: see Entry.
  sq,           \* What the thread has not submitted: <<what, queue>>.
  cq,           \* The completions that it has not handled, as `work`.
  ended,        \* Whether the connection has ended.
  \* The thread's.
  hasOld,       \* Of each queue, how many committed slots it has not back.
  hasNew,       \* And how many registered ones.
  slots,        \* How many slots each queue has been given.
  arrived,      \* Requests that have come, and whose coroutine has not started.
  serving,      \* Those whose Serve was called, and that are not answered.
  needs,        \* Of each waiter that waits, the queues that it waits for.
  marked,       \* The waiters that the mark that is under way is for.
  mark,         \* Whether one is under way.
  hidden,       \* The queues that the last mark has shown nothing of.
  take,         \* The queues that are to get a no-op once a slot is there.
  asked,        \* Those for which the kernel has yet to get it.
  pc,           \* Where the thread is.
  served,       \* All whose Serve was called.
  refused       \* The waiters that were cancelled.

kernel == <<waiting, old, new, work>>
thread == <<hasOld, hasNew, slots, arrived, serving, needs, marked, mark,
            hidden, take, asked, served, refused>>
vars == <<queueOf, queued, kernel, sq, cq, ended, thread, pc>>

Range(s) == {s[i] : i \in 1..Len(s)}
\* What a completion is of: `what` is a request, NoOp or Mark, and `isNew`
\* whether the slot was registered and not committed.
Entry(what, q, isNew) == [what |-> what, queue |-> q, isNew |-> isNew]

Init ==
  /\ queueOf \in [Requests -> Queues]
  /\ queued = <<>>
  /\ waiting = [q \in Queues |-> <<>>]
  /\ old = [q \in Queues |-> FirstSlots]
  /\ new = [q \in Queues |-> 0]
  /\ work = <<>>
  \* The kernel sends requests once each queue has a slot
  \* (fs/fuse/dev_uring.c:is_ring_ready): the last one then gets its others.
  /\ sq = IF LastQueue = {}
            THEN <<>>
            ELSE <<<<"register", CHOOSE q \in LastQueue : TRUE>>>>
  /\ cq = <<>>
  /\ ended = FALSE
  /\ hasOld = [q \in Queues |-> FirstSlots]
  /\ hasNew = [q \in Queues |-> IF q \in LastQueue THEN 1 ELSE 0]
  /\ slots = [q \in Queues |-> FirstSlots + hasNew[q]]
  /\ arrived = <<>>
  /\ serving = {}
  /\ needs = [w \in Waiters |-> {}]
  /\ marked = {}
  /\ mark = FALSE
  /\ hidden = {}
  /\ take = {}
  /\ asked = {}
  /\ pc = "submit"
  /\ served = {}
  /\ refused = {}

----------------------------------------------------------------------------
(* The kernel, Linux v6.18. *)

\* fs/fuse/dev_uring.c:fuse_uring_queue_fuse_req, and for a request that no
\* program waits for, as a RELEASE, fuse_uring_queue_bq_req while there are
\* fewer than max_background.  Which of the empty slots gets it does not matter.
Put(what, q) ==
  \/ /\ old[q] > 0
     /\ old' = [old EXCEPT ![q] = @ - 1]
     /\ work' = Append(work, Entry(what, q, FALSE))
     /\ UNCHANGED <<waiting, new>>
  \/ /\ new[q] > 0
     /\ new' = [new EXCEPT ![q] = @ - 1]
     /\ work' = Append(work, Entry(what, q, TRUE))
     /\ UNCHANGED <<waiting, old>>
  \/ /\ old[q] + new[q] = 0
     /\ waiting' = [waiting EXCEPT ![q] = Append(@, what)]
     /\ UNCHANGED <<old, new, work>>

Queue(r) ==
  /\ ~ended
  /\ r \notin Range(queued)
  /\ queued' = Append(queued, r)
  /\ Put(r, queueOf[r])
  /\ UNCHANGED <<queueOf, sq, cq, ended, thread, pc>>

\* TakeWaitingRequest, or the process of OwnRequests::Ask, some time later.
QueueNoOp(q) ==
  /\ ~ended
  /\ q \in asked
  /\ asked' = asked \ {q}
  /\ Put(NoOp, q)
  /\ UNCHANGED <<queueOf, queued, sq, cq, ended, hasOld, hasNew, slots, arrived,
                 serving, needs, marked, mark, hidden, take, pc, served,
                 refused>>

\* One entry of the submission queue.  "commit" is fuse_uring_commit_fetch,
\* "register" fuse_uring_do_register, and Mark a NOP with IORING_NOP_TW
\* (io_uring/nop.c:io_nop).
Submit ==
  /\ pc = "submit"
  /\ sq # <<>>
  /\ LET what == Head(sq)[1]
         q == Head(sq)[2]
     IN CASE what = Mark ->
               /\ work' = Append(work, Entry(Mark, q, FALSE))
               /\ UNCHANGED <<waiting, old, new, cq>>
          [] what = "register" ->
               /\ new' = [new EXCEPT ![q] = @ + 1]
               /\ UNCHANGED <<waiting, old, work, cq>>
          [] what = "commit" ->
               IF waiting[q] = <<>>
                 THEN /\ old' = [old EXCEPT ![q] = @ + 1]
                      /\ UNCHANGED <<waiting, new, work, cq>>
                 ELSE /\ cq' = Append(cq, Entry(Head(waiting[q]), q, FALSE))
                      /\ waiting' = [waiting EXCEPT ![q] = Tail(@)]
                      /\ UNCHANGED <<old, new, work>>
  /\ sq' = Tail(sq)
  /\ UNCHANGED <<queueOf, queued, ended, thread, pc>>

Submitted ==
  /\ pc = "submit"
  /\ sq = <<>>
  /\ pc' = "wait"
  /\ UNCHANGED <<queueOf, queued, kernel, sq, cq, ended, thread>>

\* fuse_uring_send_in_task, or the mark's (io_uring/io_uring.c:
\* __io_run_local_work).  One enter need not run all.
TaskWork ==
  /\ pc = "wait"
  /\ work # <<>>
  /\ cq' = Append(cq, Head(work))
  /\ work' = Tail(work)
  /\ UNCHANGED <<queueOf, queued, waiting, old, new, sq, ended, thread, pc>>

\* fuse_abort_conn.  What becomes of each slot is ring_server's.
End ==
  /\ MayEnd
  /\ ~ended
  /\ ended' = TRUE
  /\ UNCHANGED <<queueOf, queued, kernel, sq, cq, thread, pc>>

----------------------------------------------------------------------------
(* The server, fusewire/ring_server.cc. *)

Waiting == {w \in Waiters : needs[w] # {}}

\* Whether the slots show that nothing from before the mark waits at `q`.
Shown(q) ==
  \/ hasOld'[q] > 0
  \/ Mistake = "trust a new slot" /\ hasNew'[q] > 0
  \/ Mistake = "leave out a full queue" /\ hasOld'[q] + hasNew'[q] = 0

\* Ring::RunOnce returns: something has come, or a coroutine goes on, or a slot
\* was added that is to get a no-op (Lane::Wake).  It has handled all that has
\* come: Served::Arrivals::Fetched, or the mark's.  Then, before any commit,
\* LookAfterMark looks at the slots, if the mark is back.  This is one step, as
\* the kernel reads and changes none of these.
Return ==
  /\ pc = "wait"
  /\ \/ cq # <<>> \/ serving \ Stuck # {} \/ ended
     \/ \E q \in take : hasOld[q] + hasNew[q] > 0
  /\ LET came(q, isNew) == Cardinality({i \in 1..Len(cq) :
                              /\ cq[i].what # Mark
                              /\ cq[i].queue = q
                              /\ cq[i].isNew = isNew})
         back == \E i \in 1..Len(cq) : cq[i].what = Mark
     IN /\ hasOld' = [q \in Queues |-> hasOld[q] - came(q, FALSE)]
        /\ hasNew' = [q \in Queues |-> hasNew[q] - came(q, TRUE)]
        /\ arrived' = SelectSeq(cq, LAMBDA e : e.what # Mark)
        /\ IF back \/ (Mistake = "no mark" /\ mark)
             THEN /\ needs' = [w \in Waiters |->
                                 IF w \in marked
                                   THEN {q \in needs[w] : ~Shown(q)}
                                   ELSE needs[w]]
                  /\ hidden' = UNION {needs'[w] : w \in marked}
                  /\ marked' = IF back THEN {} ELSE marked
                  /\ mark' = (mark /\ ~back)
             ELSE UNCHANGED <<needs, marked, mark, hidden>>
  /\ cq' = <<>>
  /\ pc' = "start"
  /\ UNCHANGED <<queueOf, queued, kernel, sq, ended, slots, serving, take,
                 asked, served, refused>>

\* Lane::AnswerEnded: a coroutine that waited has ended.
Fetched(q) ==
  /\ hasOld' = [hasOld EXCEPT ![q] = @ + 1]
  /\ sq' = Append(sq, <<"commit", q>>)

Answer(r) ==
  /\ pc = "start"
  /\ r \in serving \ Stuck
  /\ serving' = serving \ {r}
  /\ Fetched(queueOf[r])
  /\ UNCHANGED <<queueOf, queued, kernel, cq, ended, hasNew, slots, arrived,
                 needs, marked, mark, take, asked, pc, served, refused, hidden>>

\* Lane::StartArrived.  A waiter does not get to its Serve.
Start ==
  /\ pc = "start"
  /\ arrived # <<>>
  /\ LET e == Head(arrived) IN
     CASE e.what = NoOp ->
            Fetched(e.queue) /\ UNCHANGED <<serving, served, needs>>
       [] e.what \in Waiters ->
            /\ needs' = [needs EXCEPT ![e.what] = Queues]
            /\ UNCHANGED <<sq, hasOld, serving, served>>
       [] OTHER ->
            /\ served' = served \union {e.what}
            /\ serving' = serving \union {e.what}
            /\ UNCHANGED <<sq, hasOld, needs>>
  /\ arrived' = Tail(arrived)
  /\ UNCHANGED <<queueOf, queued, kernel, cq, ended, hasNew, slots, marked, mark,
                 take, asked, pc, refused, hidden>>

\* The waiters that have come and need no queue any more.
Free == {w \in Waiters \ (served \union refused) :
           /\ w \in Range(queued)
           /\ needs[w] = {}
           /\ w \notin {e.what : e \in Range(arrived) \union Range(cq)
                                       \union Range(work)}
           /\ w \notin Range(waiting[queueOf[w]])}

GoOn ==
  /\ pc = "start"
  /\ arrived = <<>>
  /\ pc' = "slots"
  /\ served' = served \union Free
  /\ serving' = serving \union Free
  /\ UNCHANGED <<queueOf, queued, kernel, sq, cq, ended, hasOld, hasNew, slots,
                 arrived, needs, marked, mark, take, asked, refused, hidden>>

\* Lane::HandleInterrupts, after the end.
Cancel ==
  /\ pc = "slots"
  /\ ended
  /\ Waiting # {}
  /\ refused' = refused \union Waiting
  /\ needs' = [w \in Waiters |-> {}]
  /\ UNCHANGED <<queueOf, queued, kernel, sq, cq, ended, hasOld, hasNew, slots,
                 arrived, serving, marked, mark, hidden, take, asked, pc,
                 served>>

\* Lane::AddFreeSlots, then the next mark.  One that can have no slot more is
\* given up.  A waiter that no mark has been sent for needs all queues.  A
\* queue that had a reply since the last mark needs no no-op: that reply took
\* what waited, and the next mark tells.  With one each time, that could take
\* the slot before each mark, and the wait would not end.
AddSlots ==
  /\ pc = "slots"
  /\ ~(ended /\ Waiting # {})
  /\ LET full == {q \in Queues : hasOld[q] + hasNew[q] = 0}
         adds == {q \in full : slots[q] < MaxSlots /\ ~ended}
         over == {q \in full : slots[q] = MaxSlots}
         needs2 == [w \in Waiters |->
                      needs[w] \ (IF Mistake = "never give up" THEN {}
                                                             ELSE over)]
         takes == take \union (IF Mistake = "a no-op each time"
                                 THEN hidden
                                 ELSE {q \in hidden : hasOld[q] = 0})
         still == {w \in Waiting : needs2[w] # {}}
         sends == /\ ~mark
                  /\ \E w \in still : \/ needs2[w] = Queues
                                      \/ \E q \in needs2[w] : hasOld[q] > 0
         registers == [i \in 1..Cardinality(adds) |->
                         <<"register", CHOOSE q \in adds :
                             Cardinality({p \in adds : p < q}) = i - 1>>]
     IN /\ slots' = [q \in Queues |-> slots[q] + (IF q \in adds THEN 1 ELSE 0)]
        /\ hasNew' = [q \in Queues |-> hasNew[q] + (IF q \in adds THEN 1 ELSE 0)]
        \* A no-op that is queued before the slot would only wait too.
        /\ hidden' = {}
        /\ take' = (takes \intersect full) \union adds
        /\ asked' = asked \union (takes \ full)
        /\ needs' = needs2
        /\ mark' = (mark \/ sends)
        /\ marked' = IF sends THEN still ELSE marked
        /\ sq' = sq \o registers
                    \o (IF sends THEN <<<<Mark, CHOOSE q \in Queues : TRUE>>>>
                                 ELSE <<>>)
        /\ served' = served \union {w \in Waiting : needs2[w] = {}}
        /\ serving' = serving \union {w \in Waiting : needs2[w] = {}}
  /\ pc' = "submit"
  /\ UNCHANGED <<queueOf, queued, kernel, cq, ended, hasOld, arrived, refused>>

----------------------------------------------------------------------------

Thread == Submit \/ Submitted \/ Return \/ Start \/ GoOn
          \/ Cancel \/ AddSlots
Next ==
  \/ \E r \in Requests : Queue(r) \/ Answer(r)
  \/ \E q \in Queues : QueueNoOp(q)
  \/ TaskWork \/ End \/ Thread

Spec == /\ Init /\ [][Next]_vars /\ WF_vars(Thread) /\ SF_vars(TaskWork)
        /\ \A q \in Queues : WF_vars(QueueNoOp(q))
        /\ \A r \in Requests \ Stuck : SF_vars(Answer(r))

----------------------------------------------------------------------------

Before(r, w) ==
  \E i, j \in 1..Len(queued) : i < j /\ queued[i] = r /\ queued[j] = w

TypeOK ==
  /\ \A q \in Queues : old[q] <= hasOld[q] /\ new[q] <= hasNew[q]
  /\ mark \in BOOLEAN
  /\ served \intersect refused = {}

\* No queue was given up.
NoneFull == \A q \in Queues : slots[q] < MaxSlots

\* Each that was queued before a waiter is served before it, but for the other
\* waiters: no program has an answer to one of those yet, and so none has made
\* a request that relies on it.
WaitsForAll ==
  \A w \in Waiters \intersect served :
    \A r \in Requests \ Waiters : Before(r, w) => r \in served

\* The same, where a queue may be given up.
WaitsUnlessFull == NoneFull => WaitsForAll

\* The wait ends, also if others are never answered.
WaitEnds ==
  \A w \in Waiters : needs[w] # {} ~> w \in served \union refused
=============================================================================

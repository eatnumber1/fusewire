\* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
----------------------------- MODULE ring_order -----------------------------
(* The order in which one ring thread starts the requests of several queues, *)
(* as with OneRingThreadHere.  README.md says what is modelled and what not. *)
(*                                                                           *)
(* The kernel gives a request to an empty slot of its queue, and task work   *)
(* then writes it and its completion.  Without an empty slot it waits in the *)
(* queue, and the commit of a reply fetches it, and completes at once.  So   *)
(* it passes those whose task work has not run.                              *)
(*                                                                           *)
(* A slot is no more here than its queue: which one a request gets makes no  *)
(* difference to the order.                                                  *)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
  Requests,
  Queues,       \* Numbers: the thread has them in their order.
  Slots,        \* How many each queue has.
  Mistake       \* What the thread does wrong, or "none".

VARIABLES
  queueOf,      \* Each request's.
  queued,       \* The requests that programs have made, the first one first.
  waiting,      \* Of each queue, those that wait for a slot.
  free,         \* Of each queue, how many slots are empty in the kernel.
  work,         \* The requests whose task work has not run.
  sq,           \* The queues of the replies that the thread has not committed.
  cq,           \* The completions that it has not handled.
  arrived,      \* Those that it has handled, and whose request has not started.
  serving,      \* Those that have started and are not answered.
  pc,           \* Where the thread is.
  came,         \* All completions that there have been, the first one first.
  starts        \* All starts, the first one first.

vars == <<queueOf, queued, waiting, free, work, sq, cq, arrived, serving, pc,
          came, starts>>
kernel == <<waiting, free, work>>

Range(s) == {s[i] : i \in 1..Len(s)}
IsPrefix(s, t) == Len(s) <= Len(t) /\ s = SubSeq(t, 1, Len(s))
Without(s, x) == SelectSeq(s, LAMBDA y : y # x)

Init ==
  /\ queueOf \in [Requests -> Queues]
  /\ queued = <<>>
  /\ waiting = [q \in Queues |-> <<>>]
  /\ free = [q \in Queues |-> Slots]
  /\ work = <<>>
  /\ sq = <<>>
  /\ cq = <<>>
  /\ arrived = <<>>
  /\ serving = {}
  /\ pc = "submit"
  /\ came = <<>>
  /\ starts = <<>>

----------------------------------------------------------------------------
(* The kernel, Linux v6.18. *)

\* fs/fuse/dev_uring.c:fuse_uring_queue_fuse_req, and for a request that no
\* program waits for, as a RELEASE, fuse_uring_queue_bq_req while there are
\* fewer than max_background.
Queue(r) ==
  LET q == queueOf[r] IN
  /\ r \notin Range(queued)
  /\ queued' = Append(queued, r)
  /\ IF free[q] > 0
       THEN /\ free' = [free EXCEPT ![q] = @ - 1]
            /\ work' = Append(work, r)
            /\ UNCHANGED waiting
       ELSE /\ waiting' = [waiting EXCEPT ![q] = Append(@, r)]
            /\ UNCHANGED <<free, work>>
  /\ UNCHANGED <<queueOf, sq, cq, arrived, serving, pc, came, starts>>

\* fuse_uring_commit_fetch: one reply.  The next request of the queue, if one
\* waits, is there when it returns.
Commit ==
  /\ pc = "submit"
  /\ sq # <<>>
  /\ LET q == Head(sq) IN
     IF waiting[q] = <<>>
       THEN /\ free' = [free EXCEPT ![q] = @ + 1]
            /\ UNCHANGED <<waiting, cq, came>>
       ELSE /\ cq' = Append(cq, Head(waiting[q]))
            /\ came' = Append(came, Head(waiting[q]))
            /\ waiting' = [waiting EXCEPT ![q] = Tail(@)]
            /\ UNCHANGED free
  /\ sq' = Tail(sq)
  /\ UNCHANGED <<queueOf, queued, work, arrived, serving, pc, starts>>

Submitted ==
  /\ pc = "submit"
  /\ sq = <<>>
  /\ pc' = "wait"
  /\ UNCHANGED <<queueOf, queued, kernel, sq, cq, arrived, serving, came,
                 starts>>

\* fuse_uring_send_in_task, in the order of fuse_uring_queue_fuse_req
\* (io_uring/io_uring.c:__io_run_local_work).
TaskWork ==
  /\ pc = "wait"
  /\ work # <<>>
  /\ cq' = Append(cq, Head(work))
  /\ came' = Append(came, Head(work))
  /\ work' = Tail(work)
  /\ UNCHANGED <<queueOf, queued, waiting, free, sq, arrived, serving, pc,
                 starts>>

----------------------------------------------------------------------------
(* The server, fusewire/ring_server.cc. *)

\* Ring::RunOnce returns from the kernel: a request has come, or the coroutine
\* of one that is served goes on.
Return ==
  /\ pc = "wait"
  /\ cq # <<>> \/ serving # {}
  /\ pc' = "handle"
  /\ UNCHANGED <<queueOf, queued, kernel, sq, cq, arrived, serving, came,
                 starts>>

\* Served::Arrivals::Fetched.
Handle ==
  /\ pc = "handle"
  /\ cq # <<>>
  /\ arrived' = Append(arrived, Head(cq))
  /\ cq' = Tail(cq)
  /\ UNCHANGED <<queueOf, queued, kernel, sq, serving, pc, came, starts>>

\* Lane::AnswerEnded: a coroutine that waited has ended.
Answer(r) ==
  /\ pc = "handle"
  /\ serving' = serving \ {r}
  /\ sq' = Append(sq, queueOf[r])
  /\ UNCHANGED <<queueOf, queued, kernel, cq, arrived, pc, came, starts>>

\* RunOnce returns with no completion left.
Handled ==
  /\ pc = "handle"
  /\ cq = <<>>
  /\ pc' = "start"
  /\ UNCHANGED <<queueOf, queued, kernel, sq, cq, arrived, serving, came,
                 starts>>

\* The one that Lane::StartArrived takes.
Chosen ==
  IF Mistake = "start queue by queue"
    THEN CHOOSE r \in Range(arrived) :
           /\ \A s \in Range(arrived) : queueOf[r] <= queueOf[s]
           /\ \A s \in Range(arrived) :
                queueOf[r] = queueOf[s] =>
                  \E i, j \in 1..Len(arrived) :
                    i <= j /\ arrived[i] = r /\ arrived[j] = s
    ELSE Head(arrived)

\* Lane::StartArrived: the coroutine ends at once, or waits.
Start(ends) ==
  /\ pc = "start"
  /\ arrived # <<>>
  /\ LET r == Chosen IN
     /\ starts' = Append(starts, r)
     /\ arrived' = Without(arrived, r)
     /\ IF ends
          THEN sq' = Append(sq, queueOf[r]) /\ UNCHANGED serving
          ELSE serving' = serving \union {r} /\ UNCHANGED sq
  /\ UNCHANGED <<queueOf, queued, kernel, cq, pc, came>>

Started ==
  /\ pc = "start"
  /\ arrived = <<>>
  /\ pc' = "submit"
  /\ UNCHANGED <<queueOf, queued, kernel, sq, cq, arrived, serving, came,
                 starts>>

----------------------------------------------------------------------------

AnswerOne == \E r \in serving : Answer(r)
Thread == Commit \/ Submitted \/ TaskWork \/ Return \/ Handle \/ AnswerOne
          \/ Handled \/ Start(TRUE) \/ Start(FALSE) \/ Started

Next == (\E r \in Requests : Queue(r)) \/ Thread

\* Each that waits is answered some time, and the kernel runs all task work.
Spec == Init /\ [][Next]_vars /\ WF_vars(Thread) /\ SF_vars(TaskWork)
        /\ \A r \in Requests : SF_vars(Answer(r))

----------------------------------------------------------------------------

TypeOK ==
  /\ queueOf \in [Requests -> Queues]
  /\ free \in [Queues -> 0..Slots]
  /\ Range(queued) \subseteq Requests
  /\ serving \subseteq Requests
  /\ pc \in {"submit", "wait", "handle", "start"}

\* Of two requests whose completions are there, the earlier starts first.
StartsByArrival == IsPrefix(starts, came)

\* Of two that were queued, the earlier starts first.  It holds only while each
\* finds an empty slot.
StartsAsQueued == IsPrefix(starts, queued)

\* Each request starts.
EachStarts ==
  \A r \in Requests : r \in Range(queued) ~> r \in Range(starts)
=============================================================================

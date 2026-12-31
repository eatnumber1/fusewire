\* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
----------------------------- MODULE uring_end -----------------------------
(***************************************************************************)
(* The end of a connection while the kernel copies requests to and from a  *)
(* ring.  A program's request has its arguments on the program's stack: so *)
(* nothing may copy them once the program has gone on.  README.md says     *)
(* what is modelled and what is not.                                       *)
(*                                                                         *)
(* The kernel: fs/fuse/dev_uring.c and dev.c, Linux v7.3 and v6.18.        *)
(*                                                                         *)
(* There is one queue.  A step is what is done under one hold of its lock, *)
(* or one that needs none; a copy, which is made without the lock, is two. *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets, TLC

CONSTANTS
  Requests,
  Entries,       \* The ring's entries, which are the slots of the server.
  None,
  FoundEarly,    \* v6.18: fuse_uring_add_req_to_ring_ent lets a commit find
                 \* the request before it is copied.  v7.3: fuse_uring_send does
                 \* after.
  LooksUnlocked, \* v6.18: fuse_uring_commit_fetch looks at queue->stopped
                 \* before it takes the lock.
  SendsCancelled, \* v6.18: fuse_uring_send_in_task of a task that ends sends
                  \* the entry.  v7.3 ends the request and releases it.
  AnyCommit,     \* Whether the server may commit a request that the ring has
                 \* not given it.  The numbers of requests can be guessed.
                 \* One that does not commits only what it got with success.
  Mistake        \* "none", or a mistake that the model has to find.

ASSUME /\ {FoundEarly, LooksUnlocked, SendsCancelled, AnyCommit}
            \subseteq BOOLEAN
       /\ Mistake \in {"none", "tear down what is copied", "tear down once",
                       "queue after the stop", "give up what is copied"}

VARIABLES
  state,     \* [Requests -> ...]: "new", "queued" while it is FR_PENDING, "held"
             \* once an entry or the abort has it.
  ended,     \* [Requests -> Nat]: the calls of fuse_request_end.
  returned,  \* [Requests -> BOOLEAN]: the program has gone on.
  found,     \* [Requests -> Entries \cup {None}]: fuse_req::ring_entry of one
             \* that is in fpq->processing.
  ent,       \* [Entries -> ...]: fuse_ring_ent::state, and "done" once its
             \* request has ended, before it takes another.
  holds,     \* [Entries -> ...]: fuse_ring_ent::fuse_req.
  copies,    \* [Entries -> ...]: whose arguments are being copied for it.
  stopped,   \* fuse_ring_queue::stopped.
  given,     \* [Requests -> BOOLEAN]: the server has been given it, with
             \* success.
  looked,    \* [Requests -> BOOLEAN]: a commit of it has seen that the queue
             \* is not stopped.
  torn       \* [Entries -> BOOLEAN]: the teardown has come by it.

vars == <<state, ended, returned, found, ent, holds, copies, stopped, given,
          looked, torn>>

Init ==
  /\ state = [r \in Requests |-> "new"]
  /\ ended = [r \in Requests |-> 0]
  /\ returned = [r \in Requests |-> FALSE]
  /\ found = [r \in Requests |-> None]
  /\ ent = [e \in Entries |-> "available"]
  /\ holds = [e \in Entries |-> None]
  /\ copies = [e \in Entries |-> None]
  /\ stopped = FALSE
  /\ given = [r \in Requests |-> FALSE]
  /\ looked = [r \in Requests |-> FALSE]
  /\ torn = [e \in Entries |-> FALSE]

\* fuse_request_end.
End(r) == ended' = [ended EXCEPT ![r] = @ + 1]

\* fuse_uring_add_req_to_ring_ent.
Assign(e, r) ==
  /\ state' = [state EXCEPT ![r] = "held"]
  /\ ent' = [ent EXCEPT ![e] = "request"]
  /\ holds' = [holds EXCEPT ![e] = r]
  /\ found' = IF FoundEarly THEN [found EXCEPT ![r] = e] ELSE found

-----------------------------------------------------------------------------
(* The program.                                                             *)

\* fuse_uring_queue_fuse_req.
Submit(r) ==
  /\ state[r] = "new"
  /\ IF stopped /\ Mistake # "queue after the stop"
     THEN /\ state' = [state EXCEPT ![r] = "held"]
          /\ End(r)
          /\ UNCHANGED <<found, ent, holds>>
     ELSE /\ UNCHANGED ended
          /\ IF \E e \in Entries : ent[e] = "available"
             THEN \E e \in Entries : ent[e] = "available" /\ Assign(e, r)
             ELSE /\ state' = [state EXCEPT ![r] = "queued"]
                  /\ UNCHANGED <<found, ent, holds>>
  /\ UNCHANGED <<returned, copies, stopped, given, looked, torn>>

\* request_wait_answer, once the request has ended.
Return(r) ==
  /\ ended[r] > 0
  /\ ~returned[r]
  /\ returned' = [returned EXCEPT ![r] = TRUE]
  /\ UNCHANGED <<state, ended, found, ent, holds, copies, stopped, given,
                 looked, torn>>

\* The program is killed: fuse_uring_remove_pending_req.
GiveUp(r) ==
  /\ ~returned[r]
  /\ \/ state[r] = "queued"
     \/ Mistake = "give up what is copied" /\ state[r] = "held"
  /\ state' = [state EXCEPT ![r] = "held"]
  /\ returned' = [returned EXCEPT ![r] = TRUE]
  /\ UNCHANGED <<ended, found, ent, holds, copies, stopped, given, looked,
                 torn>>

-----------------------------------------------------------------------------
(* The server's task, which alone copies: at once in a commit, and as task  *)
(* work for a request that a program has just made.                         *)

\* fuse_uring_copy_to_ring.
StartSend(e) ==
  /\ ent[e] = "request"
  /\ copies[e] = None
  /\ copies' = [copies EXCEPT ![e] = holds[e]]
  /\ UNCHANGED <<state, ended, returned, found, ent, holds, stopped, given,
                 looked, torn>>

\* fuse_uring_send.
Send(e) ==
  /\ ent[e] = "request"
  /\ copies[e] # None
  /\ copies' = [copies EXCEPT ![e] = None]
  /\ ent' = [ent EXCEPT ![e] = "userspace"]
  /\ found' = IF FoundEarly THEN found ELSE [found EXCEPT ![holds[e]] = e]
  /\ given' = [given EXCEPT ![holds[e]] = TRUE]
  /\ UNCHANGED <<state, ended, returned, holds, stopped, looked, torn>>

\* fuse_uring_req_end, once the copy to the ring failed or the reply is copied.
EndCopied(e) ==
  /\ ent[e] \in {"request", "commit"}
  /\ copies[e] # None
  /\ copies' = [copies EXCEPT ![e] = None]
  /\ ent' = [ent EXCEPT ![e] = "done"]
  /\ found' = [found EXCEPT ![copies[e]] = None]
  /\ holds' = [holds EXCEPT ![e] = None]
  /\ End(copies[e])
  /\ UNCHANGED <<state, returned, stopped, given, looked, torn>>

\* fuse_uring_send_in_task of a task that ends.  The completion says that it
\* failed: nothing was copied.
CancelSend(e) ==
  /\ ent[e] = "request"
  /\ copies[e] = None
  /\ IF SendsCancelled
     THEN /\ ent' = [ent EXCEPT ![e] = "userspace"]
          /\ found' = IF FoundEarly THEN found
                      ELSE [found EXCEPT ![holds[e]] = e]
          /\ UNCHANGED <<holds, ended>>
     ELSE /\ ent' = [ent EXCEPT ![e] = "released"]
          /\ holds' = [holds EXCEPT ![e] = None]
          /\ found' = [found EXCEPT ![holds[e]] = None]
          /\ End(holds[e])
  /\ UNCHANGED <<state, returned, copies, stopped, given, looked, torn>>

\* fuse_uring_get_next_fuse_req.
Next1(e) ==
  /\ ent[e] = "done"
  /\ IF \E r \in Requests : state[r] = "queued"
     THEN \E r \in Requests : state[r] = "queued" /\ Assign(e, r)
     ELSE /\ ent' = [ent EXCEPT ![e] = "available"]
          /\ UNCHANGED <<state, found, holds>>
  /\ UNCHANGED <<ended, returned, copies, stopped, given, looked, torn>>

-----------------------------------------------------------------------------
(* The server commits: fuse_uring_commit_fetch.                             *)

\* A server that commits what it was given does so after it has it.
MayCommit(r) == AnyCommit \/ given[r]

LookUnlocked(r) ==
  /\ LooksUnlocked
  /\ MayCommit(r)
  /\ ~stopped
  /\ ~looked[r]
  /\ looked' = [looked EXCEPT ![r] = TRUE]
  /\ UNCHANGED <<state, ended, returned, found, ent, holds, copies, stopped,
                 given, torn>>

Commit(r) ==
  LET e == found[r] IN
  /\ MayCommit(r)
  /\ IF LooksUnlocked THEN looked[r] ELSE ~stopped
  /\ looked' = [looked EXCEPT ![r] = FALSE]
  /\ e # None
  /\ found' = [found EXCEPT ![r] = None]
  /\ IF ent[e] = "userspace"
     THEN /\ ent' = [ent EXCEPT ![e] = "commit"]
          /\ copies' = [copies EXCEPT ![e] = r]
          /\ UNCHANGED ended
     ELSE \* fuse_ring_ent_set_commit fails.
          /\ End(r)
          /\ UNCHANGED <<ent, copies>>
  /\ UNCHANGED <<state, returned, holds, stopped, given, torn>>

-----------------------------------------------------------------------------
(* The abort, and io_uring's cancellation.                                  *)

\* fuse_uring_abort_end_queue_requests.
Stop ==
  /\ ~stopped
  /\ stopped' = TRUE
  /\ state' = [r \in Requests |->
                 IF state[r] = "queued" THEN "taken" ELSE state[r]]
  /\ UNCHANGED <<ended, returned, found, ent, holds, copies, given, looked,
                 torn>>

EndTaken(r) ==
  /\ state[r] = "taken"
  /\ state' = [state EXCEPT ![r] = "held"]
  /\ End(r)
  /\ UNCHANGED <<returned, found, ent, holds, copies, stopped, given, looked,
                 torn>>

\* fuse_uring_stop_list_entries, which a delayed work calls again and again.
Tear(e) ==
  /\ stopped
  /\ Mistake = "tear down once" => ~torn[e]
  /\ \/ ent[e] \in {"available", "userspace"}
     \/ Mistake = "tear down what is copied" /\ ent[e] = "commit"
     \/ Mistake = "tear down once"
  /\ torn' = [torn EXCEPT ![e] = TRUE]
  /\ ent' = [ent EXCEPT ![e] =
               IF @ \in {"available", "userspace"}
                  \/ Mistake = "tear down what is copied"
               THEN "teardown" ELSE @]
  /\ UNCHANGED <<state, ended, returned, found, holds, copies, stopped, given,
                 looked>>

\* fuse_uring_entry_teardown.
EndTorn(e) ==
  /\ ent[e] = "teardown"
  /\ ent' = [ent EXCEPT ![e] = "released"]
  /\ holds' = [holds EXCEPT ![e] = None]
  /\ IF holds[e] = None THEN UNCHANGED <<found, ended>>
     ELSE /\ found' = [found EXCEPT ![holds[e]] = None]
          /\ End(holds[e])
  /\ UNCHANGED <<state, returned, copies, stopped, given, looked, torn>>

\* fuse_uring_cancel.
Cancel(e) ==
  /\ ent[e] = "available"
  /\ ent' = [ent EXCEPT ![e] = "released"]
  /\ UNCHANGED <<state, ended, returned, found, holds, copies, stopped, given,
                 looked, torn>>

-----------------------------------------------------------------------------

OfRequest(r) == Submit(r) \/ Return(r) \/ GiveUp(r) \/ Commit(r) \/ EndTaken(r)
OfEntry(e) ==
  \/ StartSend(e) \/ Send(e) \/ EndCopied(e) \/ CancelSend(e) \/ Next1(e)
  \/ Tear(e) \/ EndTorn(e) \/ Cancel(e)

Next ==
  \/ \E r \in Requests : OfRequest(r) \/ LookUnlocked(r)
  \/ \E e \in Entries : OfEntry(e)
  \/ Stop

\* The server need not commit, nor a program make a request, nor anyone abort.
Fairness ==
  /\ \A r \in Requests : WF_vars(Return(r)) /\ WF_vars(EndTaken(r))
  /\ \A e \in Entries :
       /\ WF_vars(Send(e) \/ EndCopied(e))
       /\ WF_vars(Next1(e))
       /\ WF_vars(Tear(e))
       /\ WF_vars(EndTorn(e))

\* An ASSUMPTION about the server, not a thing that the kernel does: task work
\* waits for the server's task.  With DEFER_TASKRUN, which fusewire's server
\* has, that task runs it when it enters io_uring for completions, or ends.  So
\* the server goes on doing that, or exits.
ServerRuns == \A e \in Entries : WF_vars(StartSend(e) \/ CancelSend(e))

Spec == Init /\ [][Next]_vars /\ Fairness /\ ServerRuns

\* The same without it: nothing makes the server's task run the task work.
SpecWithoutServer == Init /\ [][Next]_vars /\ Fairness

\* What is copied is of a request whose program waits.
NoCopyAfterReturn ==
  \A e \in Entries : copies[e] # None => ~returned[copies[e]]

\* fuse_request_end puts the request.  A second call does not run args->end
\* again (FR_FINISHED), but it puts, or writes to, one that may be freed.
EndedOnce == \A r \in Requests : ended[r] <= 1

\* The abort ends each request, also when the server commits nothing more.  It
\* needs ServerRuns.
AbortEndsRequests ==
  \A r \in Requests : (stopped /\ state[r] # "new") ~> returned[r]
=============================================================================

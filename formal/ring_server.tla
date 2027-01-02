\* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
---------------------------- MODULE ring_server ----------------------------
(***************************************************************************)
(* The threads of a RingServer and the kernel's side of their rings: the   *)
(* slots, the ones that a thread adds, the interrupts, and the end of a    *)
(* connection.  README.md says what is modelled and what is not.           *)
(*                                                                         *)
(* The server: fusewire/ring_server.cc, ring_slot.cc, device_messages.cc   *)
(* and own_requests.cc.                                                    *)
(* The kernel: fs/fuse/dev_uring.c and dev.c, Linux v6.18.                 *)
(* The ring: ringwork/ring.cc.                                             *)
(*                                                                         *)
(* A lane is a thread with its ring and the one queue of its CPU.  What a  *)
(* lane does in one call of the kernel, or between two such calls, is one  *)
(* step where no other thread and no program can tell the difference.      *)
(*                                                                         *)
(* This is not the whole: a thread with several queues is in two modules   *)
(* of their own, which take its slots and its steps from here.  They are   *)
(* ring_order.tla, the order in which it starts their requests, and        *)
(* ring_wait.tla, how one waits for all that were queued before it.        *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets, kernel_interrupts

CONSTANTS
  Lanes,         \* The threads.
  Requests,      \* The requests that programs make.
  LaneOf,        \* [Requests -> Lanes]: the CPU that its program runs on.
  WaitsFor,      \* [Requests -> SUBSET Requests]: it is answered only once
                 \* these are, as a lock's is once the unlock is.
  Stuck,         \* The requests that are answered only if they are cancelled.
  File,          \* When the kernel has the server's own file (OwnFile), which
                 \* TakeWaitingRequest needs: "there" from the start, "later",
                 \* or "never".  Without it OwnRequests::Ask follows.
  AskWorks,      \* Whether the kernel lets Ask call ustat(2).
  Signalled,     \* The requests whose program may get a signal.
  FirstSlots,    \* kSlotsOfQueue.
  MaxSlots,      \* The most slots that a lane of the model can have.
  MayEnd,        \* Whether something may end the connection: an unmount, a
                 \* stop or a program's write to the `abort` file.
  MayFail,       \* Whether the kernel may refuse a slot, as with ENOMEM.
  Works,         \* The lanes whose thread runs RequestServer::Work, which ends
                 \* only if it fails (MayFail) or is cancelled.
  ForgetsFirst,  \* RequestServer::ForgetsFirst.
  OwnCpu,        \* Whether a lane runs on the CPU of its queue.
  MayUseCpu,     \* Whether the process may run on it, which Ask needs.
  Mistake        \* "none", or a mistake that the model has to find.

ASSUME /\ LaneOf \in [Requests -> Lanes]
       /\ WaitsFor \in [Requests -> SUBSET Requests]
       /\ Stuck \subseteq Requests
       /\ Signalled \subseteq Requests
       /\ Works \subseteq Lanes
       /\ FirstSlots \in 1..MaxSlots
       /\ {MayEnd, MayFail, ForgetsFirst, AskWorks, OwnCpu,
           MayUseCpu} \subseteq BOOLEAN
       /\ File \in {"there", "later", "never"}
       /\ OwnCpu => MayUseCpu
       /\ Mistake \in {"none", "add no slot", "add without a wake",
                       "take no waiting request", "interrupts first",
                       "cancel once", "free at the end", "keep a failure",
                       "ask who serves it", "do not cancel the work",
                       "keep a failure of the work",
                       "do not wait for the work",
                       "tell no thread of the file"}

VARIABLES
  \* The programs and the kernel.
  req,        \* [Requests -> ...]: "new", "waiting" in a queue, "given" to an
              \* entry, "done".
  signal,     \* [Requests -> ...]: "none", "sent" to the server as an
              \* interrupt, "lost" by the kernel.
  phase,      \* How far fuse_abort_conn is: "connected", "ending" once
              \* somebody has asked for it, "disconnected", "device" once the
              \* device says so, "stopped" once the queues are.
  queue,      \* [Lanes -> Seq]: fuse_req_queue.
  ent,        \* [Slots -> ...]: the state of the kernel's entry: "none",
              \* "avail", "work" (a request is assigned, and the task work of
              \* the lane is to send it), "commit" (between the reply and the
              \* next request), "user", "released".
  entReq,     \* [Slots -> request]: what the entry has.
  device,     \* The interrupts that a read of /dev/fuse gives.
  \* What lies between the kernel and a lane.
  sq,         \* [Lanes -> Seq]: commands started and not submitted.
  cq,         \* [Lanes -> Seq]: completions that the lane has not handled.
  wake,       \* [Lanes -> BOOLEAN]: whether the eventfd is written.
  \* The server.
  file,       \* OwnFile::known().
  pc,         \* [Lanes -> ...]: where the thread is in its loop.
  slot,       \* [Slots -> ...]: the coroutine: "none", "kernel" while a
              \* command is out, "serving", "ended", "failed".
  serves,     \* [Slots -> request]: header().
  cancelled,  \* The slots whose coroutine is cancelled.
  added,      \* [Lanes -> BOOLEAN]: whether TakeWaiting has to follow, as the
              \* queue has a slot more (Queue::take), or the server its file.
  asks,       \* [Lanes -> Nat]: the processes of OwnRequests::Ask that have yet
              \* to call ustat on the lane's CPU.
  interrupts, \* [Lanes -> SUBSET Requests]: Lane::interrupts_.
  cancelAll,  \* [Lanes -> BOOLEAN]: Lane::cancel_all_.
  sawEnd,     \* [Lanes -> BOOLEAN]: RunToEnd's `ended`.
  reported,   \* [Lanes -> BOOLEAN]: RunToEnd's `reported`.
  reader,     \* [Lanes -> ...]: the lane's DeviceReader: "polls" or "ended".
  work        \* [Lanes -> ...]: the coroutine RequestServer::Work: "runs",
              \* "cancelled", "ended", "failed".

vars == <<req, signal, phase, queue, ent, entReq, device, sq, cq, wake, file,
          pc, slot, serves, cancelled, added, asks, interrupts, cancelAll,
          sawEnd, reported, reader, work>>

Slots == Lanes \X (1..MaxSlots)
SlotsOf(l) == {s \in Slots : s[1] = l}
\* The request that TakeWaitingRequest has the kernel send, FUSE_NOTIFY_REPLY.
Notify == "notify"
\* The request of a process of OwnRequests::Ask, FUSE_STATFS.
Own == "own"
None == "none"

Range(f) == {f[i] : i \in DOMAIN f}
\* The first of the entries that are free, in the order of the model.  The
\* kernel's order among them makes no difference: they are alike.
FirstFree(l) == CHOOSE i \in 1..MaxSlots :
                  /\ ent[<<l, i>>] = "avail"
                  /\ \A j \in 1..(i - 1) : ent[<<l, j>>] # "avail"
HasFree(l) == \E s \in SlotsOf(l) : ent[s] = "avail"

Connected == phase \in {"connected", "ending"}
DeviceOpen == phase \in {"connected", "ending", "disconnected"}
Stopped == phase = "stopped"

Made(l) == {s \in SlotsOf(l) : slot[s] # "none"}
Serving(l) == {s \in SlotsOf(l) : slot[s] = "serving"}

-----------------------------------------------------------------------------
(* The start is over: each lane has registered its first slots, and the     *)
(* kernel has all of them (is_ring_ready), which is when it lets the first  *)
(* request through.                                                         *)
Init ==
  /\ req = [r \in Requests |-> "new"]
  /\ signal = [r \in Requests |-> "none"]
  /\ phase = "connected"
  /\ queue = [l \in Lanes |-> <<>>]
  /\ ent = [s \in Slots |-> IF s[2] <= FirstSlots THEN "avail" ELSE "none"]
  /\ entReq = [s \in Slots |-> None]
  /\ device = {}
  /\ sq = [l \in Lanes |-> <<>>]
  /\ cq = [l \in Lanes |-> <<>>]
  /\ wake = [l \in Lanes |-> FALSE]
  /\ file = (File = "there")
  /\ pc = [l \in Lanes |-> "enter"]
  /\ slot = [s \in Slots |-> IF s[2] <= FirstSlots THEN "kernel" ELSE "none"]
  /\ serves = [s \in Slots |-> None]
  /\ cancelled = {}
  /\ added = [l \in Lanes |-> FALSE]
  /\ asks = [l \in Lanes |-> 0]
  /\ interrupts = [l \in Lanes |-> {}]
  /\ cancelAll = [l \in Lanes |-> FALSE]
  /\ sawEnd = [l \in Lanes |-> FALSE]
  /\ reported = [l \in Lanes |-> FALSE]
  /\ reader = [l \in Lanes |-> "polls"]
  /\ work = [l \in Lanes |-> IF l \in Works THEN "runs" ELSE "ended"]

serverVars == <<pc, slot, serves, cancelled, added, asks, interrupts,
                cancelAll, sawEnd, reported, reader, work>>
ringVars == <<sq, cq, wake>>

-----------------------------------------------------------------------------
(* The programs, and the kernel on their behalf.                            *)

\* fuse_uring_queue_fuse_req: `r` goes to a free entry, whose lane then sends
\* it, or waits in the queue.
QueueRequest(l, r) ==
  IF HasFree(l)
    THEN LET s == <<l, FirstFree(l)>> IN
         /\ ent' = [ent EXCEPT ![s] = "work"]
         /\ entReq' = [entReq EXCEPT ![s] = r]
         /\ UNCHANGED queue
    ELSE /\ queue' = [queue EXCEPT ![l] = Append(@, r)]
         /\ UNCHANGED <<ent, entReq>>

\* A program makes the request `r`.  fuse_get_req refuses it once `connected`
\* is clear, but the queue asks only whether it is stopped itself: so a request
\* that passed the first before the end may still come to the queue after it.
Send(r) ==
  /\ req[r] = "new"
  /\ \/ /\ ~Stopped
        /\ req' = [req EXCEPT ![r] =
                     IF HasFree(LaneOf[r]) THEN "given" ELSE "waiting"]
        /\ QueueRequest(LaneOf[r], r)
     \/ /\ ~Connected
        /\ req' = [req EXCEPT ![r] = "done"]
        /\ UNCHANGED <<ent, entReq, queue>>
  /\ UNCHANGED <<signal, phase, device, ringVars, serverVars>>

\* The process of an Ask calls ustat, on the CPU of `l`.  As for Send.
SendOwn(l) ==
  /\ asks[l] > 0
  /\ asks' = [asks EXCEPT ![l] = @ - 1]
  /\ \/ ~Stopped /\ QueueRequest(l, Own)
     \/ ~Connected /\ UNCHANGED <<ent, entReq, queue>>
  /\ UNCHANGED <<req, signal, phase, device, ringVars, pc, slot, serves,
                 cancelled, added, interrupts, cancelAll, sawEnd, reported,
                 reader, work>>

\* Whether the kernel has sent `r` to the server (FR_SENT) and has no reply.
Sent(r) == \E s \in Slots : ent[s] = "user" /\ entReq[s] = r

\* A signal interrupts the program of `r` (request_wait_answer).  If the
\* request is not sent yet, the kernel says nothing of it, now or later: over
\* the ring it does not look again when it sends the request.  A signal that
\* kills the program also takes a request that waits out of the queue
\* (fuse_uring_remove_pending_req): that is not modelled.
\* That it says nothing of one that is not sent is in the table of the kernels
\* (kernel_interrupts).
Signal(r) ==
  /\ r \in Signalled
  /\ req[r] \in {"waiting", "given"}
  /\ signal[r] = "none"
  /\ IF DeviceOpen /\ (Sent(r) \/ ~InterruptsAwaitedAloneEveryKernel)
       THEN /\ signal' = [signal EXCEPT ![r] = "sent"]
            /\ device' = device \cup {r}
       ELSE /\ signal' = [signal EXCEPT ![r] = "lost"]
            /\ UNCHANGED device
  /\ UNCHANGED <<req, phase, queue, ent, entReq, ringVars, serverVars>>

(* fuse_abort_conn, in its order.                                           *)
AskForEnd ==
  /\ MayEnd
  /\ phase = "connected"
  /\ phase' = "ending"
  /\ UNCHANGED <<req, signal, queue, ent, entReq, device, ringVars, serverVars>>
Disconnect ==
  /\ phase = "ending"
  /\ phase' = "disconnected"
  /\ UNCHANGED <<req, signal, queue, ent, entReq, device, ringVars, serverVars>>
EndDevice ==
  /\ phase = "disconnected"
  /\ phase' = "device"
  /\ device' = {}
  /\ UNCHANGED <<req, signal, queue, ent, entReq, ringVars, serverVars>>
\* fuse_uring_abort_end_requests: those that wait fail.
StopQueues ==
  /\ phase = "device"
  /\ phase' = "stopped"
  /\ req' = [r \in Requests |->
               IF \E l \in Lanes : r \in Range(queue[l]) THEN "done"
               ELSE req[r]]
  /\ queue' = [l \in Lanes |-> <<>>]
  /\ UNCHANGED <<signal, ent, entReq, device, ringVars, serverVars>>
\* fuse_uring_entry_teardown.  It comes again until no entry is left, so an
\* entry that is between two states now is met later.
Teardown(s) ==
  /\ Stopped
  /\ ent[s] \in {"avail", "user"}
  /\ ent' = [ent EXCEPT ![s] = "released"]
  /\ entReq' = [entReq EXCEPT ![s] = None]
  \* An entry that is free has a command, which ends with ENOTCONN.
  /\ cq' = IF ent[s] = "avail"
             THEN [cq EXCEPT ![s[1]] = Append(@, <<"end", s>>)]
             ELSE cq
  /\ req' = IF ent[s] = "user" /\ entReq[s] \in Requests
              THEN [req EXCEPT ![entReq[s]] = "done"]
              ELSE req
  /\ UNCHANGED <<signal, phase, queue, device, sq, wake, serverVars>>

-----------------------------------------------------------------------------
(* Ring::RunOnce: the lane is in io_uring_enter.  IORING_SETUP_DEFER_TASKRUN *)
(* has the kernel do the task work of a ring only here.                     *)

\* The kernel sends the request of the entry `s`: FR_SENT, and a completion
\* that this same call leaves in the ring.
Give(s, r) ==
  /\ ent' = [ent EXCEPT ![s] = "user"]
  /\ entReq' = [entReq EXCEPT ![s] = r]
  /\ cq' = [cq EXCEPT ![s[1]] = Append(@, <<"request", s, r>>)]

\* fuse_uring_send_in_task.
TaskWork(s) ==
  /\ pc[s[1]] = "enter"
  /\ ent[s] = "work"
  /\ Give(s, entReq[s])
  /\ UNCHANGED <<req, signal, phase, queue, device, sq, wake, serverVars>>

\* The kernel takes the first command that the lane has started.
Submit(l) ==
  /\ pc[l] = "enter"
  /\ sq[l] # <<>>
  /\ LET command == Head(sq[l])
         s == command[2]
         Fails(how) ==
           /\ cq' = [cq EXCEPT ![l] = Append(@, <<how, s>>)]
           /\ UNCHANGED <<req, ent, entReq, device>>
     IN
     /\ sq' = [sq EXCEPT ![l] = Tail(@)]
     /\ IF command[1] = "register"
          \* fuse_uring_do_register.  It does not look at the queue.
          THEN \/ /\ Connected
                  /\ ent' = [ent EXCEPT ![s] = "avail"]
                  /\ UNCHANGED <<req, entReq, cq, device>>
               \/ /\ ~Connected
                  /\ Fails("end")
               \/ /\ MayFail
                  /\ Fails("failure")
          \* fuse_uring_commit_fetch, up to the end of the request.
          ELSE IF ~Connected
            THEN Fails("end")
            ELSE /\ ent' = [ent EXCEPT ![s] = "commit"]
                 /\ entReq' = [entReq EXCEPT ![s] = None]
                 /\ req' = IF entReq[s] \in Requests
                             THEN [req EXCEPT ![entReq[s]] = "done"]
                             ELSE req
                 /\ device' = device \ {entReq[s]}
                 /\ UNCHANGED cq
  /\ UNCHANGED <<signal, phase, queue, wake, serverVars>>

\* fuse_uring_next_fuse_req, which the same call goes on with.
NextRequest(s) ==
  /\ ent[s] = "commit"
  /\ LET l == s[1] IN
     IF queue[l] = <<>>
       THEN /\ ent' = [ent EXCEPT ![s] = "avail"]
            /\ UNCHANGED <<req, queue, entReq, cq>>
       ELSE LET r == Head(queue[l]) IN
            /\ queue' = [queue EXCEPT ![l] = Tail(@)]
            /\ req' = IF r \in Requests THEN [req EXCEPT ![r] = "given"]
                      ELSE req
            /\ Give(s, r)
  /\ UNCHANGED <<signal, phase, device, sq, wake, serverVars>>

Has(l, what) == \E i \in DOMAIN cq[l] : cq[l][i][1] = what
\* The polls of the eventfd and of /dev/fuse complete.
SeeWake(l) ==
  /\ pc[l] = "enter"
  /\ wake[l]
  /\ ~Has(l, "wake")
  /\ cq' = [cq EXCEPT ![l] = Append(@, <<"wake", None>>)]
  /\ UNCHANGED <<req, signal, phase, queue, ent, entReq, device, sq, wake,
                 serverVars>>
\* A message completes the poll of one lane that polls (EPOLLEXCLUSIVE), or of
\* more if they poll again while it is still there.  The end completes all.
SeeDevice(l) ==
  /\ pc[l] = "enter"
  /\ reader[l] = "polls"
  /\ device # {} \/ ~DeviceOpen
  /\ ~Has(l, "device")
  /\ cq' = [cq EXCEPT ![l] = Append(@, <<"device", None>>)]
  /\ UNCHANGED <<req, signal, phase, queue, ent, entReq, device, sq, wake,
                 serverVars>>

\* All is submitted and something has completed: io_uring_enter returns.
Return(l) ==
  /\ pc[l] = "enter"
  /\ sq[l] = <<>>
  /\ cq[l] # <<>>
  /\ \A s \in SlotsOf(l) : ent[s] # "commit"
  /\ pc' = [pc EXCEPT ![l] = "reap"]
  /\ UNCHANGED <<req, signal, phase, queue, ent, entReq, device, ringVars,
                 slot, serves, cancelled, added, asks, interrupts, cancelAll,
                 sawEnd, reported, reader, work>>

-----------------------------------------------------------------------------
(* Ring::RunOnce: the lane handles the completions, and so runs coroutines. *)

\* The requests whose number the memory of a slot of `l` has (RingSlot::Has).
\* The kernel writes it before FR_SENT.  It stays after the reply, but nothing
\* comes of an interrupt then.
Holds(l) == IF Mistake = "ask who serves it"
              THEN {serves[s] : s \in Serving(l)}
              ELSE {entReq[s] : s \in {t \in SlotsOf(l) : ent[t] = "user"}}

\* DeviceMessages reads all that is there and has RingServer::Interrupt tell the
\* lane that has the request, and wake it.  That is once RunOnce has returned,
\* and sooner here, as for Reply.
ReadDevice ==
  /\ device' = {}
  /\ interrupts' = [l \in Lanes |-> interrupts[l] \cup (device \cap Holds(l))]
  /\ wake' = [l \in Lanes |-> wake[l] \/ device \cap Holds(l) # {}]

\* The coroutine of `s` has its answer: RingSlot::TakeReply, and Fetch submits.
\* That is once RunOnce has returned, and sooner here: the kernel sees nothing
\* of it before the next RunOnce.  What the slot had is forgotten, so that
\* states which differ in it alone are one.
Reply(s) ==
  /\ serves' = [serves EXCEPT ![s] = None]
  /\ cancelled' = cancelled \ {s}
  /\ slot' = [slot EXCEPT ![s] = "kernel"]
  /\ sq' = [sq EXCEPT ![s[1]] = Append(@, <<"commit", s>>)]

\* Whether the file system can answer `r` now.
Answerable(r) == /\ r \notin Stuck
                 /\ \A other \in WaitsFor[r] : req[other] = "done"

Serve(s, r) ==
  /\ slot' = [slot EXCEPT ![s] = "serving"]
  /\ serves' = [serves EXCEPT ![s] = r]
  /\ UNCHANGED <<sq, cancelled>>

\* RingSlot::Finished takes the request that the kernel put into `s`, and
\* Lane::StartArrived starts its coroutine.  That is after HandleInterrupts, and
\* before it here: an interrupt between the two is remembered, and the coroutine
\* starts cancelled, so it comes to the same.
\* OwnRequests::Serve answers one of its own at once, before any forgets.
Take(l, s, r) ==
  /\ IF r \in {Notify, Own}
       THEN /\ Reply(s)
            /\ UNCHANGED <<device, interrupts, wake>>
       ELSE IF ForgetsFirst
         THEN /\ ReadDevice
              /\ IF ~DeviceOpen THEN Reply(s)
                 ELSE Serve(s, r)
         ELSE /\ Serve(s, r)
              /\ UNCHANGED <<device, interrupts, wake>>

Handle(l) ==
  /\ pc[l] = "reap"
  /\ cq[l] # <<>>
  /\ cq' = [cq EXCEPT ![l] = Tail(@)]
  /\ LET what == Head(cq[l])[1]
         s == Head(cq[l])[2]
     IN
     CASE what = "wake" ->
            /\ wake' = [wake EXCEPT ![l] = FALSE]
            /\ UNCHANGED <<device, sq, slot, serves, cancelled, interrupts,
                           reader>>
       [] what = "device" ->
            /\ IF DeviceOpen
                 THEN /\ ReadDevice
                      /\ UNCHANGED reader
                 ELSE /\ reader' = [reader EXCEPT ![l] = "ended"]
                      /\ UNCHANGED <<wake, device, interrupts>>
            /\ UNCHANGED <<sq, slot, serves, cancelled>>
       [] what = "request" ->
            /\ Take(l, s, Head(cq[l])[3])
            /\ UNCHANGED reader
       \* What the file system awaited has finished.
       [] what = "answer" ->
            /\ Reply(s)
            /\ UNCHANGED <<wake, device, interrupts, reader>>
       [] what \in {"end", "failure"} ->
            /\ slot' = [slot EXCEPT ![s] =
                          IF what = "end" THEN "ended" ELSE "failed"]
            /\ UNCHANGED <<wake, device, sq, serves, cancelled, interrupts,
                           reader>>
       [] what = "work" ->
            UNCHANGED <<wake, device, sq, slot, serves, cancelled, interrupts,
                        reader>>
  /\ work' = IF Head(cq[l])[1] = "work"
               THEN [work EXCEPT ![l] = Head(cq[l])[2]] ELSE work
  /\ UNCHANGED <<req, signal, phase, queue, ent, entReq, pc, added, asks,
                 cancelAll, sawEnd, reported>>

\* What the coroutine of `s` awaits finishes: the operation is done, or it was
\* cancelled.  The lane sees that at its next completion.
FinishOperation(s) ==
  /\ slot[s] = "serving"
  /\ <<"answer", s>> \notin Range(cq[s[1]])
  /\ s \in cancelled \/ Answerable(serves[s])
  /\ cq' = [cq EXCEPT ![s[1]] = Append(@, <<"answer", s>>)]
  /\ UNCHANGED <<req, signal, phase, queue, ent, entReq, device, sq, wake,
                 serverVars>>

\* What the server's own work awaits finishes, or it was cancelled.
FinishWork(l) ==
  /\ work[l] = "cancelled" \/ (work[l] = "runs" /\ MayFail)
  /\ {<<"work", "ended">>, <<"work", "failed">>} \cap Range(cq[l]) = {}
  /\ cq' = [cq EXCEPT ![l] = Append(@,
               <<"work", IF work[l] = "runs" THEN "failed" ELSE "ended">>)]
  /\ UNCHANGED <<req, signal, phase, queue, ent, entReq, device, sq, wake,
                 serverVars>>

-----------------------------------------------------------------------------
(* The rest of RunToEnd's loop.                                             *)

\* RunOnce returns once it finds no completion, and Lane::HandleInterrupts
\* follows.
HandleInterrupts(l) ==
  /\ pc[l] = "reap"
  /\ cq[l] = <<>> \/ Mistake = "interrupts first"
  /\ cancelled' = cancelled \cup
       {s \in Serving(l) : cancelAll[l] \/ serves[s] \in interrupts[l]}
  /\ interrupts' = [interrupts EXCEPT ![l] = {}]
  /\ cancelAll' = IF Mistake = "cancel once"
                    THEN [cancelAll EXCEPT ![l] = FALSE] ELSE cancelAll
  /\ work' = IF /\ cancelAll[l] /\ work[l] = "runs"
                /\ Mistake # "do not cancel the work"
               THEN [work EXCEPT ![l] = "cancelled"] ELSE work
  /\ pc' = [pc EXCEPT ![l] = IF cq[l] = <<>> THEN "ended" ELSE "reap"]
  /\ UNCHANGED <<req, signal, phase, queue, ent, entReq, device, ringVars,
                 slot, serves, added, asks, sawEnd, reported, reader>>

SeesEnd(l) == \/ \E s \in SlotsOf(l) : slot[s] = "ended"
              \/ reader[l] = "ended"
AllEnded(l) == /\ \A s \in Made(l) : slot[s] \in {"ended", "failed"}
               /\ reader[l] = "ended"
               /\ \/ work[l] \in {"ended", "failed"}
                  \/ Mistake = "do not wait for the work"
CheckEnded(l) ==
  /\ pc[l] = "ended"
  /\ LET fails == /\ ~reported[l]
                  /\ \E s \in SlotsOf(l) : slot[s] = "failed"
                  /\ Mistake # "keep a failure"
         workFails == /\ work[l] = "failed"
                      /\ Mistake # "keep a failure of the work"
         ends == SeesEnd(l) /\ ~sawEnd[l]
         \* The lanes that are still in RingServer::lanes_.
         told == {m \in Lanes : pc[m] # "exited"}
     IN
     \* Connection::Fail.
     /\ phase' = IF (fails \/ workFails) /\ phase = "connected"
                   THEN "ending" ELSE phase
     /\ reported' = [reported EXCEPT ![l] = @ \/ fails]
     /\ sawEnd' = [sawEnd EXCEPT ![l] = @ \/ ends]
     /\ cancelAll' = [m \in Lanes |-> cancelAll[m] \/ (ends /\ m \in told)]
     /\ wake' = [m \in Lanes |-> wake[m] \/ (ends /\ m \in told)]
  /\ LET leaves == \/ AllEnded(l)
                   \/ Mistake = "free at the end" /\ SeesEnd(l)
     IN pc' = [pc EXCEPT ![l] = IF leaves THEN "exited" ELSE "slots"]
  /\ UNCHANGED <<req, signal, queue, ent, entReq, device, sq, cq, slot, serves,
                 cancelled, added, asks, interrupts, reader, work>>

\* Lane::TakeWaiting, the cheap way: the kernel sends a request of its own to
\* the queue of the CPU that this runs on.
CanTakeWaiting == OwnCpu /\ file /\ ~Stopped
\* As in Send, the end may come between the kernel's two looks.  If the cheap
\* way fails, OwnRequests::Ask starts a process, or fails if that may not run.
\* That it cannot start one, for a limit on threads, is not modelled.
TakeWaiting(l) ==
  \/ CanTakeWaiting /\ QueueRequest(l, Notify) /\ UNCHANGED asks
  \/ /\ ~CanTakeWaiting \/ ~Connected
     /\ asks' = IF MayUseCpu /\ AskWorks
                   THEN [asks EXCEPT ![l] = @ + 1] ELSE asks
     /\ UNCHANGED <<ent, entReq, queue>>

\* The kernel has the file, and OwnFile's thread tells each lane, whose requests
\* may have waited since a time when neither way worked.  That its own lookup
\* waits for a slot too is not modelled: the file comes at any time.
MakeFile ==
  /\ File = "later" /\ ~file /\ Connected
  /\ file' = TRUE
  /\ IF Mistake = "tell no thread of the file"
       THEN UNCHANGED <<added, wake>>
       ELSE /\ added' = [l \in Lanes |-> TRUE]
            /\ wake' = [l \in Lanes |-> wake[l] \/ pc[l] # "exited"]
  /\ UNCHANGED <<req, signal, phase, queue, ent, entReq, device, sq, cq, pc,
                 slot, serves, cancelled, asks, interrupts, cancelAll, sawEnd,
                 reported, reader, work>>

AddFreeSlots(l) ==
  /\ pc[l] = "slots"
  /\ pc' = [pc EXCEPT ![l] = "enter"]
  /\ IF cancelAll[l]
       THEN UNCHANGED <<slot, sq, added, asks, wake, ent, entReq, queue>>
     ELSE IF Made(l) = Serving(l) /\ Mistake # "add no slot"
       THEN LET s == <<l, Cardinality(Made(l)) + 1>> IN
            /\ slot' = [slot EXCEPT ![s] = "kernel"]
            /\ sq' = [sq EXCEPT ![l] = Append(@, <<"register", s>>)]
            /\ added' = [added EXCEPT ![l] = TRUE]
            /\ wake' = [wake EXCEPT ![l] = @ \/ Mistake # "add without a wake"]
            /\ UNCHANGED <<asks, ent, entReq, queue>>
     ELSE IF added[l]
       THEN /\ added' = [added EXCEPT ![l] = FALSE]
            /\ IF Mistake = "take no waiting request"
                 THEN UNCHANGED <<asks, ent, entReq, queue>>
                 ELSE TakeWaiting(l)
            /\ UNCHANGED <<slot, sq, wake>>
     ELSE UNCHANGED <<slot, sq, added, asks, wake, ent, entReq, queue>>
  /\ UNCHANGED <<req, signal, phase, device, cq, serves, cancelled, interrupts,
                 cancelAll, sawEnd, reported, reader, work>>

-----------------------------------------------------------------------------
LaneStep(l) ==
  \/ Submit(l) \/ SeeWake(l) \/ Return(l) \/ Handle(l)
  \/ HandleInterrupts(l) \/ CheckEnded(l) \/ AddFreeSlots(l)
Abort == Disconnect \/ EndDevice \/ StopQueues

\* Every other step leaves the file.
Keep(step) == step /\ UNCHANGED file

Next ==
  \/ MakeFile
  \/ \E r \in Requests : Keep(Send(r)) \/ Keep(Signal(r))
  \/ Keep(AskForEnd) \/ Keep(Abort)
  \/ \E s \in Slots : \/ Keep(Teardown(s)) \/ Keep(TaskWork(s))
                      \/ Keep(NextRequest(s)) \/ Keep(FinishOperation(s))
  \/ \E l \in Lanes : \/ Keep(LaneStep(l)) \/ Keep(SeeDevice(l))
                      \/ Keep(SendOwn(l)) \/ Keep(FinishWork(l))

\* The threads run, the kernel goes on with what it has begun, and what a
\* coroutine awaits finishes if it can.  That what is cancelled finishes is
\* assumed of the file system: a call that a thread of the pool has begun, or a
\* part under co::Shielded, runs to its end first.  No program has to do
\* anything, but each request that another waits for is made (Send).
Fairness ==
  /\ WF_vars(MakeFile)
  /\ WF_vars(Keep(Abort))
  \* The kernel wakes one, and no other while that one has not read.
  /\ WF_vars(\E l \in Lanes : Keep(SeeDevice(l)))
  /\ \A r \in Requests : WF_vars(Keep(Send(r)))
  /\ \A s \in Slots : /\ WF_vars(Keep(Teardown(s)))
                      /\ WF_vars(Keep(TaskWork(s)))
                      /\ WF_vars(Keep(NextRequest(s)))
                      /\ WF_vars(Keep(FinishOperation(s)))
  /\ \A l \in Lanes : /\ WF_vars(Keep(LaneStep(l)))
                      /\ WF_vars(Keep(SendOwn(l)))
                      \* It need not fail.
                      /\ WF_vars(work[l] = "cancelled" /\ Keep(FinishWork(l)))

Spec == Init /\ [][Next]_vars /\ Fairness

-----------------------------------------------------------------------------
(* What is to hold.                                                         *)

TypeOK ==
  /\ req \in [Requests -> {"new", "waiting", "given", "done"}]
  /\ signal \in [Requests -> {"none", "sent", "lost"}]
  /\ phase \in {"connected", "ending", "disconnected", "device", "stopped"}
  /\ \A l \in Lanes : Range(queue[l]) \subseteq Requests \cup {Notify, Own}
  /\ ent \in [Slots -> {"none", "avail", "work", "commit", "user", "released"}]
  /\ entReq \in [Slots -> Requests \cup {Notify, Own, None}]
  /\ device \subseteq Requests
  /\ wake \in [Lanes -> BOOLEAN]
  /\ file \in BOOLEAN
  /\ pc \in [Lanes -> {"enter", "reap", "ended", "slots", "exited"}]
  /\ slot \in [Slots -> {"none", "kernel", "serving", "ended", "failed"}]
  /\ serves \in [Slots -> Requests \cup {Notify, None}]
  /\ cancelled \subseteq Slots
  /\ added \in [Lanes -> BOOLEAN]
  /\ asks \in [Lanes -> 0..MaxSlots]
  /\ interrupts \in [Lanes -> SUBSET Requests]
  /\ cancelAll \in [Lanes -> BOOLEAN]
  /\ sawEnd \in [Lanes -> BOOLEAN]
  /\ reported \in [Lanes -> BOOLEAN]
  /\ reader \in [Lanes -> {"polls", "ended"}]
  /\ work \in [Lanes -> {"runs", "cancelled", "ended", "failed"}]

\* Two coroutines never serve one request.
ServedOnce ==
  \A s, t \in Slots :
    (s # t /\ slot[s] = "serving" /\ slot[t] = "serving")
      => serves[s] # serves[t]

\* The memory of a slot is freed with its lane.  The kernel writes to it only
\* while it has a command of the slot.
NoWriteAfterFree ==
  \A s \in Slots :
    pc[s[1]] = "exited" => ent[s] \notin {"avail", "work", "commit"}

\* The server's own work is over before its lane goes.
WorkIsOver ==
  \A l \in Lanes : pc[l] = "exited" => work[l] \in {"ended", "failed"}

\* The model has room for each slot that a lane adds.
RoomForSlots ==
  \A l \in Lanes :
    pc[l] = "slots" /\ ~cancelAll[l] /\ Made(l) = Serving(l)
      => Cardinality(Made(l)) < MaxSlots

\* Each request is answered, though others wait: for those that wait for it,
\* or for ever.
EveryRequestAnswered ==
  \A r \in Requests \ Stuck : <>(req[r] = "done")

\* An interrupt that the kernel sends ends the request, though it would wait
\* for ever if it were not cancelled.
InterruptEnds ==
  \A r \in Requests : (signal[r] = "sent") ~> (req[r] = "done")

\* A slot or a queue that failed ends the connection, or programs would wait for
\* it for ever.  So does the server's own work.
FailureEnds ==
  /\ (\E s \in Slots : slot[s] = "failed") ~> (phase # "connected")
  /\ (\E l \in Lanes : work[l] = "failed") ~> (phase # "connected")
\* Once the connection ends, every thread does, so Connection::Serve returns.
EndEndsThreads == \A l \in Lanes : (phase # "connected") ~> (pc[l] = "exited")
=============================================================================

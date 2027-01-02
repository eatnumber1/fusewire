# Models of the ring server

Five models of what the threads of a `RingServer` and the kernel do at the same
time, in TLA+. The checker TLC goes through every order of the steps, for a few
requests, slots and threads, and tests what has to hold in each state. A test
that runs the server sees some of those orders, and a review as many as the
reader thinks of.

| Model | What it covers |
| --- | --- |
| [kernel_holds.tla](kernel_holds.tla) | The lookups of a node, which the kernel and `KernelHolds` both count, while replies go through the ring and forgets through `/dev/fuse` |
| [ring_server.tla](ring_server.tla) | The threads, their slots and the kernel's entries for them: the slots that are added, the interrupts, and the end of a connection. [MCring_server.tla](MCring_server.tla) has the values for its constants |
| [cpu_ring.tla](cpu_ring.tla) | The threads of one CPU that make calls that may block themselves, and steal from a list what others have not started. |
| [ring_order.tla](ring_order.tla) | The order in which one thread starts the requests of several queues, as with `OneRingThreadHere` |
| [ring_wait.tla](ring_wait.tla) | How a request waits for all that the kernel queued before it (`RequestServer::AfterQueued`) |
| [uring_end.tla](uring_end.tla) | The end of a connection while the kernel copies requests to and from the ring. It is of the kernel alone |

The first five describe the code as it is, against Linux 6.18.68, and the steps
of all but `cpu_ring` name the function that each stands for. The last describes
Linux 7.3 and 6.18 so. dircachefs, whose
[formal/README.md](https://github.com/eatnumber1/dircachefs/blob/main/formal/README.md#tla-in-five-minutes)
explains TLA+ in five minutes, has the rule that runs TLC.

## What has to hold

| Property | In words |
| --- | --- |
| `NodeFound` | A request that names a node finds it: no program gets `ESTALE` for a file that it has |
| `CountsAgree` | The server's count is the kernel's and what is under way between them. So it keeps no node for ever, and lets go of none too early |
| `ForgetsServedFirst` | With `ForgetsFirst`, every forget that was queued before a request is served, and the file system has done what follows it, before its method runs |
| `EveryRequestAnswered` | A request is answered though others wait for it. This does not hold for a CPU that the process may not use: see below |
| `InterruptEnds` | An interrupt that the kernel sends cancels its request, which then ends, if what is cancelled finishes |
| `EndEndsThreads` | Once the connection ends every thread does, so `Connection::Serve` returns. Each request that is served is cancelled, also one that comes after the end, and so is the server's `Work`. This too needs what is cancelled to finish |
| `FailureEnds` | A slot that the kernel refuses ends the connection, and so does a failure of the server's `Work` |
| `WorkIsOver` | No thread ends before the server's `Work` has |
| `NoWriteAfterFree` | No slot is freed while the kernel may write to it |
| `NothingHeldUp` | A thread in a call has only the request of that call, and none can come to it. This and the rest are `cpu_ring`'s |
| `OneIsFree` | At least one thread of a CPU is in no call |
| `NoneLost` | A request that is not answered is in one place, and an answered one in none |
| `GivenIsSeen` | While something is on the list, a thread runs that will look at it, or one is about to wake another |
| `EnoughSlots` | The slots do not grow without end |
| `ListsAgree` | The lists have the requests that the slots say |
| `StartedStays` | A request that has started never changes its thread |
| `NoStaleInterrupt` | No interrupt is left once its request is answered, so none reaches the next one |
| `Served` | A request ends or gets into a call of its own, also when no call ever returns |
| `DeviceRead` | Each message of `/dev/fuse` is read, also when no call ever returns |
| `StartsByArrival` | Of two requests that have come to a thread, the one whose completion came first starts first, whatever their queues are. This is `ring_order`'s |
| `WaitsForAll` | When a request that waits for others goes on, each that was queued before it has started, whichever queue it is of. This and the next two are `ring_wait`'s |
| `WaitsUnlessFull` | The same where a queue can have no slot more: but for those of such a queue |
| `WaitEnds` | The wait ends, also if some of the requests before it are never answered, and if the connection ends |
| `NoCopyAfterReturn` | The kernel copies no arguments of a request whose program has gone on: they were on its stack. This and the rest are `uring_end`'s |
| `EndedOnce` | The kernel ends a request once, so it frees none that is in use |
| `AbortEndsRequests` | After an abort each request ends, also when the server commits nothing more. It needs `ServerRuns`, below |
| `PagesStay` | With zero copy, a request whose data is in pages is served and answered by the thread whose ring it came to, and is not given away. |

## What the models found

`EveryRequestAnswered` failed in three ways. In each a request waited in the
kernel although a slot was free, and stayed there until another was answered.
That is for ever if the other waits for it, as a lock does for the unlock. The
server's own file (`OwnFile`) mends the first two, and `OwnRequests::Ask` the
third, and all where there is no such file. A test holds each:

- `ring_none_served`: **no slot serves a request when `AddFreeSlots` looks.**
  This was not known before. A thread adds a slot, and in the same `RunOnce` the
  requests that were served finish. So no node of theirs was left to ask with.
- `ring_without_file`: every request that is served is about a directory, and
  the server has no file of its own.
- `ring_other_cpu`: the thread does not run on the CPU of the queue.

The file may come only while requests wait, and `ustat` may be refused until
then. `ring_file_comes_later` shows that all are answered once it is there, as
its thread tells each lane. The mistake `tell no thread of the file` shows that
this is needed.

Where `OwnRequests::Ask` has no effect, a request still waits so: the test
`ring_gap_cpu_not_allowed` holds one such case, a CPU that the process may not
use, so whoever mends it sees the test fail. The others are not modelled.

The other properties hold. For the kernel's part of that, `RunOnce` returns only
once it has handled every completion, and the ring has `DEFER_TASKRUN`: so a
thread that sees an interrupt has seen its request before. The mistake
`interrupts first` shows that this is needed. The thread that reads the
interrupt may be another, and quicker: so it looks for the request in the memory
that the kernel writes, and not among those that are served. The mistake
`ask who serves it` shows that.

The kernel's own end of a ring had two faults, which 6.18.39, 7.1.4 and 7.2 do
not have. 6.18 to 6.18.38 and 6.19 to 7.1.3 do, and so do 6.14.11, 6.15.11,
6.16.12 and 6.17.13. That comes from reading the `dev_uring.c` of 6.18 and 7.3
and from the model: no kernel was made to show them. Which releases have them
is a match of text, the lines that the two fixes took out, in the source of
each:

- A commit finds a request before it is copied to the ring. It ends the
  request, and the kernel reads on from a stack that is gone
  (`uring_end_6_18_any_commit`). The entry still names the request, so it is
  ended again: at once if the copy then fails, else by an abort
  (`uring_end_6_18_any_commit_ended_twice`). Only a server that commits what
  the ring has not given it does this: with one that does not,
  `uring_end_6_18_test` holds. Linux commit 1efd3d474fc0 mends it
  (`uring_end_6_18_with_1efd3d474fc0`).
- A commit looks whether the queue is stopped before it has the lock. An abort
  then ends the same request too (`uring_end_6_18_ended_twice`). This can
  happen to a server that does nothing wrong. Linux commit b70a3aca1693 mends
  it (`uring_end_6_18_with_b70a3aca1693`).

The second end is not harmless. `FR_FINISHED` keeps `args->end` from running
twice, and then `fuse_request_end` only puts the request. But the memory is not
safe: a synchronous request has two references and gets three puts, and a
background one, which has one, is written to after it was freed.

`ServerRuns` is an assumption about the server. A request that a program makes
is copied by task work, which waits for the server's task. With `DEFER_TASKRUN`
it runs when that task enters io_uring for completions, or ends. The abort does
not reach an entry whose request waits there. So with a server that is alive and
does neither, a program waits for ever after an abort, and no signal ends its
wait (`uring_end_server_stays_away`).

6.18.39 also changed what is done with such a send when the task ends: it ends
the request, and does not send the entry. The model has that as
`SendsCancelled`.

A thread with several queues started what had come to one of them, and then what
had come to the next. So an OPEN could start before the RELEASE of a file whose
`close` had returned before the `open` was called, if the two were on different
CPUs. `ring_order` has that as the mistake `start queue by queue`.

`WaitEnds` failed in a first design of `AfterQueued`. A queue of which a mark
shows nothing gets a request of the thread's own. That request can take the one
free slot before the next mark, which then shows nothing again, and so on for
ever. Now a queue that has had a reply since the mark gets none. `ring_wait` has
the first design as the mistake `a no-op each time`.

`StartsByArrival` is not the order in which the kernel queued them. A request
that finds no empty slot comes only when a reply frees one, and may then pass
one that was queued before it at another queue, or be passed
(`ring_order_full_queue`). With a slot for each the two orders are the same
(`ring_order_room`), but for what the model leaves out: the kernel holds a
request that no program waits for, as a RELEASE, though a slot is free, while
`max_background` of them are not answered and its queue has one of those
(`fs/fuse/dev_uring.c:fuse_uring_flush_bg`).

A server for which that matters asks for the order of the kernel with
`AfterQueued`. The wait rests on these facts of Linux 6.18 to 7.3, each of which
is a step of `ring_wait`:

- A RELEASE is queued before the `close` returns
  (`fs/fuse/file.c:fuse_file_put`), and a program that waits for a request has
  sent nothing after it. So an order of the queues is an order of the programs.
- A request gets an empty slot of its queue, or waits in the queue
  (`fs/fuse/dev_uring.c:fuse_uring_queue_fuse_req` and
  `fuse_uring_queue_bq_req`).
- What is queued comes to the ring by task work, in its order
  (`io_uring/io_uring.c:__io_run_local_work`). A NOP with `IORING_NOP_TW` takes
  the same way (`io_uring/nop.c:io_nop`). That is the mark. The end of an
  `io_uring_enter` is none: one call may leave some of that work.
- A commit takes the oldest request that waits in its queue
  (`fs/fuse/dev_uring.c:fuse_uring_commit_fetch`). So a slot that was committed
  and is still empty says that none waits.
- A slot that is registered takes none
  (`fs/fuse/dev_uring.c:fuse_uring_do_register`), so it says nothing.

## Mistakes that the models find

A model that finds nothing may be one that cannot. So each has mistakes that it
is given one at a time, by the constant `Mistake`, and a test that TLC finds
each: counting a lookup after the reply, looking at the interrupts before all
completions, cancelling only once, and so on. [BUILD.bazel](BUILD.bazel) lists
them.

`kernel_holds` also takes constants from `kernel_lookups`, a module that is made
from [table.txt](../kernel/extract/table.txt): what the kernels do with the
lookup of an entry, and whether each gives back all those of an inode. A test
whose name begins with `plant_` changes a row of one release there, and TLC has
to find that `CountsAgree` fails. The steps themselves are written by hand.
`ring_server` has `kernel_interrupts` in the same way: a kernel that interrupts
a request before the server has it would leave it waiting for ever.

An entry with attributes that the kernel refuses has no right count:
`fuse_lookup_name` drops it without a word, and `fuse_dentry_revalidate` counts
its lookup first. So the server must refuse it. The mistakes `take any entry`
and `count no invalid entry` show both sides.

## What is not modelled

- **The code itself.** Nothing compares the models with a run of it. Who changes
  a step of the server that a model has, changes the model in the same commit.
- **Larger numbers** than those in the `.cfg` files: 2 threads, 3 requests and 4
  slots of one queue at most. The real first number of slots is 32, not 1 or 2.
- The pool's steps of `ring_server` are those of a queue with one thread. With
  more threads, `cpu_ring` has the calls.
- In `cpu_ring`, which place of a ring's table the pages of a slot have. It says
  only which thread serves and answers a request that has pages.
- In `cpu_ring`: two programs whose requests may both block, for which TLC did
  not finish. Up to 3 threads and 3 programs, not both at once. The messages of
  `/dev/fuse` and the end have 2 threads and 2 programs at most. An interrupt
  has them only where no request blocks. With calls it has one program, whose
  request blocks or waits for the signal: with two, TLC went through 25 million
  states, found nothing, and did not finish.
- The lookup of the server's own file, which may wait for a slot itself. In the
  model the file comes at any time. If its lookup never gets a slot and `ustat`
  is refused, requests wait as in the gap above.
- In `ring_order`: the limit on background requests, queues that several threads
  serve, for which the server promises no order, the slots that are added, and
  forgets, for which a request may still wait once it has started.
- In `ring_wait`: the limit on background requests. What the kernel holds back
  for it is not waited for. Nor the forgets, for which a request may wait
  before its turn: whoever waits for it waits for that too
  (`QueuedFirst::Coming`), which `device_messages_test` checks. Nor a slot for
  the thread's own request that can't be asked for: that queue is given up, as
  one that is full.
- The start: `ring_server` begins when the kernel has the first slots of each
  queue. Nor a ring that fails, whose slots are leaked.
- **The limit on the slots of a queue for zero copy**, 4095 where a buffer has 1
  MiB. A request more waits until another is answered (`Lane::TakePlace`), so
  `EveryRequestAnswered` does not hold beyond it.
- **A cancelled operation that goes on.** The models assume that what is
  cancelled finishes. A system call that a thread of the pool has begun, or a
  part under `co::Shielded`, runs to its end first. While such a call blocks,
  its request, its thread and `Connection::Serve` wait for it.
- A signal that comes before the kernel has sent the request to the server.
  Linux 6.18 says nothing of it to a server with a ring, so the program waits
  for the whole of its request. The model has that as `signal = "lost"`, and
  `InterruptEnds` leaves it out. If the signal kills the program and the request
  is still in the queue, the kernel takes it out. That is not modelled: it
  leaves the queue shorter, and the program does not wait.
- An `Ask` that has no effect for a limit on threads, or because the process may
  not use the mount (`allow_other`). The request then waits as in the gap above.
- An interrupt and the end of a connection in one run, and a refused slot
  together with either.
- The end of a connection with two lanes while one of them asks for a request of
  its own. `ring_late_without_file` has it with one lane.
- Background requests, which the kernel holds back by a limit of its own, open
  files, and a number that the file system gives to a second node.
- In `uring_end`: background requests, which have one reference and whose
  arguments are not on a stack. 7.3's buffer pools, with which a request may
  stay queued while an entry is available. 7.3's zero copy, where the teardown
  ends a request and leaves its pages registered: a privileged server can then
  still reach them after the program has gone on, and `NoCopyAfterReturn` says
  nothing of that. Entries that are registered during the run, and entries that
  are freed.
- The order of the kernel's memory accesses, and of the server's: each step is
  as if at one moment, which the locks of both sides are there for.

## Running them

`bazel test //formal/...` runs all. The log of a test has TLC's output, with the
steps that lead to a violation. To try something by hand, with a Java and
[tla2tools.jar](https://github.com/tlaplus/tlaplus/releases/tag/v1.7.4), in a
copy of this directory:

```sh
java -jar tla2tools.jar -config ring_slots.cfg MCring_server
```

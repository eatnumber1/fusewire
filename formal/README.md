# Models of the ring server

Two models of what the threads of a `RingServer` and the kernel do at the same
time, in TLA+. The checker TLC goes through every order of the steps, for a few
requests, slots and threads, and tests what has to hold in each state. A test
that runs the server sees some of those orders, and a review as many as the
reader thinks of.

| Model | What it covers |
| --- | --- |
| [kernel_holds.tla](kernel_holds.tla) | The lookups of a node, which the kernel and `KernelHolds` both count, while replies go through the ring and forgets through `/dev/fuse` |
| [ring_server.tla](ring_server.tla) | The threads, their slots and the kernel's entries for them: the slots that are added, the interrupts, and the end of a connection. [MCring_server.tla](MCring_server.tla) has the values for its constants |

They describe the code as it is, against Linux 6.18.68. Each step names the
function that it stands for. dircachefs, whose
[formal/README.md](https://github.com/eatnumber1/dircachefs/blob/main/formal/README.md#tla-in-five-minutes)
explains TLA+ in five minutes, has the rule that runs TLC.

## What has to hold

| Property | In words |
| --- | --- |
| `NodeFound` | A request that names a node finds it: no program gets `ESTALE` for a file that it has |
| `CountsAgree` | The server's count is the kernel's and what is under way between them. So it keeps no node for ever, and lets go of none too early |
| `ForgetsServedFirst` | With `ForgetsFirst`, every forget that was queued before a request is served before its method runs |
| `EveryRequestAnswered` | A request is answered though others wait for it. This does not hold: see below |
| `InterruptEnds` | An interrupt that the kernel sends cancels its request, which then ends, if what is cancelled finishes |
| `EndEndsThreads` | Once the connection ends every thread does, so `Connection::Serve` returns. Each request that is served is cancelled, also one that comes after the end. This too needs what is cancelled to finish |
| `FailureEnds` | A slot that the kernel refuses ends the connection |
| `NoWriteAfterFree` | No slot is freed while the kernel may write to it |

## What the models found

`EveryRequestAnswered` fails in three ways. In each a request waits in the
kernel although a slot is free, and stays there until another is answered. That
is for ever if the other waits for it, as a lock does for the unlock. The tests
`ring_gap_*` hold each one, so whoever mends it sees the test fail.

- `none_served`: **no slot serves a request when `AddFreeSlots` looks.** This
  was not known before. A thread adds a slot, and in the same `RunOnce` the
  requests that were served finish. `Lane::TakeWaiting` then has no node to ask
  with, and `added` is cleared all the same, so nothing asks again. The replies
  that go out next take one waiting request each, and the others stay. It takes
  more waiting requests than those that finished.
- `directories`: every request that is served is about a directory
  (`kSlotsOfQueue`'s comment).
- `other_cpu`: the queue is that of a CPU which the process may not use (the
  same comment).

The other properties hold. For the kernel's part of that, `RunOnce` returns only
once it has handled every completion, and the ring has `DEFER_TASKRUN`: so a
thread that sees an interrupt has seen its request before. The mistake
`interrupts first` shows that this is needed. The thread that reads the
interrupt may be another, and quicker: so it looks for the request in the memory
that the kernel writes, and not among those that are served. The mistake
`ask who serves it` shows that.

## Mistakes that the models find

A model that finds nothing may be one that cannot. So each has mistakes that it
is given one at a time, by the constant `Mistake`, and a test that TLC finds
each: counting a lookup after the reply, looking at the interrupts before all
completions, cancelling only once, and so on. [BUILD.bazel](BUILD.bazel) lists
them.

## What is not modelled

- **The code itself.** Nothing compares the models with a run of it. Who changes
  a step of the server that a model has, changes the model in the same commit.
- **Larger numbers** than those in the `.cfg` files: 2 threads, 3 requests and 4
  slots of one queue at most. The real first number of slots is 32, not 1 or 2.
- The start: `ring_server` begins when the kernel has the first slots of each
  queue. Nor a ring that fails, whose slots are leaked.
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
- An interrupt and the end of a connection in one run, and a refused slot
  together with either.
- Background requests, which the kernel holds back by a limit of its own, open
  files, and a number that the file system gives to a second node.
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

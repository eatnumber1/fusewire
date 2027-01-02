# fusewire: design

fusewire is a C++ library for writing FUSE file systems on Linux. It speaks the
kernel's protocol itself, without libfuse, and it holds that protocol against
the kernel's own source.

This document is the whole design: what each part does, why it is so, how it is
known to be right, and what is missing. It describes the repository as of
2026-12-28. [README.md](/README.md) says how to build, test and submit. A header
has the contract of its class, and wins over this document where the two differ.

## 1. Purpose

A FUSE server answers the requests that programs make of its files. fusewire
does all of that work which is the same for every file system:

- It turns the kernel's bytes into typed requests, and typed results into the
  kernel's bytes.
- It runs the threads that take the requests, and ends them.
- It keeps what the kernel holds a reference to, and lets go when the kernel
  does.
- It passes on a signal to the program that waits, as a cancellation.

The file system says what its files are, and nothing about the protocol.

### Goals

1. **Correct against the kernel, not against a manual.** The kernel's source is
   the specification. What the decoder expects comes from a table that a program
   derives from `fs/fuse`, for each supported kernel.
2. **One way to serve.** A file system is a class of C++ coroutines, served over
   io_uring. russ, 2026-12-27: "Fusewire should become a fuse library for using
   fuse over io_uring." and "There should not even be library bindings generated
   that don't use coroutines + io_uring".
3. **A request that waits holds up no other**, unless the kernel gives no way to
   avoid it.
4. **A change of the kernel is noticed.** When a new kernel sends something
   else, a test fails and says what.

### Not goals

- libfuse's interface, or a fallback to it.
- CUSE, virtio-fs and DAX. The table leaves their protocols out.
- A fallback for a kernel without the ring. The start fails and says what is
  missing.
- Settings. russ, 2026-12-27: "NO NEW KNOBS". What the library can decide, it
  decides, and the number of slots is an example.

## 2. Where it stands

The library has one server, `Connection`, which serves over io_uring and reads
`/dev/fuse` only for what the kernel does not send on a ring. It has
threads for each CPU and is tested on Linux 6.18 and 7.3. Only the examples and
the tests here use it yet.

An older server, which carried every request over `/dev/fuse`, was removed on
2026-12-28 ([section 7](#7-the-server-that-was-removed)). dircachefs still uses
a commit from before that.
[Section 11](#11-what-is-missing) says what stands before its move, and
[section 12](#12-the-order-of-the-work) the order of the work.

## 3. The parts

```text
          the kernel's fs/fuse
      |                          |
  requests and replies     INIT, forgets, interrupts,
  (io_uring commands)      notices (/dev/fuse)
      |                          |
      v                          v
  RingSlot                 AnswerInit, DeviceMessages, notices
      |                          |
      +---------+----------------+
                |
            RingServer      8 threads for each CPU, each with a ring
                |
         FileSystemServer   decodes, finds nodes and files, encodes
            |        |
     KernelHolds   fuse_wire
                |
            FileSystem      written by the user of the library
```

`Connection` puts these together, and is all that a server needs to name beside
its `FileSystem`. The code is in three areas:

| Directory | What it has | Who depends on it |
| --- | --- | --- |
| `fusewire/` | The library, its unit tests and its guest tests | Other projects |
| `kernel/` | What the kernel does: the analysis of its source, and tests of running kernels | Tests and proofs here; dircachefs reads its lists |
| `proofs/` | Proofs of the decoder and of what the encoders compute | CI |
| `formal/` | Models of the ring server's concurrency | CI |

## 4. The wire format

`fuse_wire` is the one place that reads or writes the structs of
`<linux/fuse.h>`. It makes no system call and keeps no state, so it can be
proved.

**Requests.** `DecodeDeviceMessage` takes a message of `/dev/fuse`.
`DecodeRingRequest` takes the three parts of a request on the ring: the header,
the opcode's struct and the payload. Both give a `DecodedRequest`: the header,
and a variant with one struct for each opcode. Names and data point into the
message, and nothing is copied.

**It refuses, and does not guess.** A message whose lengths disagree with its
structs is `EIO`, which no correct kernel causes. One case is let through: when
an opcode's struct is the last part and is longer than expected, a later kernel
has added to it, and the known prefix is read. Before a name or data the same
growth is refused, because the two cannot be told apart.

**Opcodes that only some are asked for.** The kernel sends `GETLK`, `SETLK` and
`SETLKW` only to a file system that grants a lock flag (`kPosixLocks`,
`kFlockLocks`); otherwise it keeps the locks itself, at no cost here. It sends
`SYNCFS` only for `kHasSyncfs`, which Linux 7.4 honours for a server of
`/dev/fuse`. `POLL` has no flag: the kernel asks until the answer is `ENOSYS`,
which it gets the first time if the file system has no method `Poll`.

**Opcodes that are not served.** `BMAP` and unknown opcodes decode to
`UnsupportedRequest`, which is answered `ENOSYS`. The kernel then stops asking
for that operation. For this reason an `ENOSYS` from a file system's own method
becomes `EOPNOTSUPP` (`ReplyError`): otherwise one failure would turn the
operation off for the life of the mount.

**Replies.** Each kind has an encoder that returns an array of the exact size.
`DirentWriter` fills a buffer with directory entries and stops at the first that
does not fit.

**INIT.** `InitGrants` can grant only what the kernel offered. The file system
chooses flags and limits (`InitChoice`). `AnswerInit` adds those that the ring
server depends on: `FUSE_INIT_EXT`, `FUSE_OVER_IO_URING` and
`FUSE_PARALLEL_DIROPS`. The kernel's own request timeout is never asked for.

**The version.** The library is compiled against one pinned header, protocol
7.46. `fuse_layout_test` compares what it uses of that header with the header of
each supported kernel.

## 5. Serving over the ring

### What goes which way

The ring carries only what awaits a reply. The kernel still uses `/dev/fuse` for
the rest, so the server reads both.

| What | Way |
| --- | --- |
| The first exchange, INIT | `/dev/fuse` |
| Requests and their replies | The ring |
| Forgets | `/dev/fuse`, but for one that the kernel sends as a request, when it could not use an entry of a `READDIRPLUS` |
| Interrupts | `/dev/fuse` |
| Notices from the server to the kernel | `/dev/fuse` |

### The start

1. `RequireKernelRing` refuses a kernel before Linux 6.18, and one whose switch
   `enable_uring` is off, as it is by default. fusewire never turns it on,
   because it is the whole machine's (russ, 2026-12-27: "no, don't override this
   if it's off"). The error says what the administrator can do. This comes
   before the mount, because the kernel reads the switch when it sends INIT.
   On 6.18 to 6.18.38 and 6.19 to 7.1.3, whose ring has faults
   ([formal/README.md](/formal/README.md)), it only logs a warning, because a
   refusal would refuse distribution kernels that have the fix.
2. The caller opens `/dev/fuse` and mounts it, best where no other program sees
   the mount yet.
3. `Connection::Start` finds the connection's number, opens its `abort` file,
   answers INIT and starts the threads of the caller's plan. It returns when
   each queue of the kernel has its slots. The kernel holds every request back
   until then.
4. The caller shows the mount to others and calls `Connection::Serve`.

A start that fails ends the connection, so no program is left waiting.

### Threads, queues and slots

The kernel has one queue for each CPU that the machine can have, and puts a
request on the queue of the CPU that the program ran on. `PlanRingThreads` makes
8 threads for each CPU that the process may use, fixed to that CPU, which share
its queue ([below](#calls-that-block)). The queues of any other CPUs go to one
thread more on the nearest CPU. `OneRingThreadHere` instead plans one thread for
all queues, for a file system that is written for one thread. Its calls go to
the shared pool. A thread that has queues for itself starts their requests in
the order in which they came to its ring, whichever queue each came from
([formal/ring_order.tla](formal/ring_order.tla)). The threads that share a queue
keep no order between them.

A CPU may go offline and come back. The kernel then has its thread run on any
CPU, and does not undo that. So a thread that wakes on another CPU than its own
binds itself again, if it can. Without that a `stat` from the CPU took 80 us
instead of 10 once it was back (Linux 6.18.44, 4 CPUs). The queue of a CPU that
was offline at the start keeps the thread that it got then.

A server on many CPUs needs room for the rings and stacks of all those threads.
Linux 6.14 to 7.2 counts 44 KiB for each ring against `RLIMIT_MEMLOCK`, without
`CAP_IPC_LOCK` and for all processes of the user together
(`io_uring/memmap.c:io_create_region`): 8 MiB are 186 rings, so 8 threads on
each of 23 CPUs (measured). Linux before 6.14 counts none, and 7.3 none again
(b59cabf9b4ac), nor does an older one that has that fix. Each thread also has a
stack of 8 MiB of address space, which `RLIMIT_DATA` counts. If the first thread
of a CPU gets no ring, the start fails and names the limit. If a later one gets
none, the CPU has fewer threads, and the log says why.

A `RingSlot` is memory for one request at a time, and its reply is written over
the request. The reply and the wait for the next request are one command. Each
request has a coroutine of its own, the file system's. It gets a `SlotRequest`,
with which it can read the request and write the reply, but can't send it.

The kernel writes a request into the slot's payload, or a message of `/dev/fuse`
into its buffer, without pinning the page. A `fork` of any thread at that moment
makes the page copy-on-write, and a write of this process beside the request
would then leave it with a copy that the request is not in. So both are
bedrock's `UnforkedMemory`, which a fork leaves out. In ordinary memory a stress
run on Linux 6.18.44 spoiled 12 of 47,039 requests of the ring and 66 of 43,654
of `/dev/fuse`, and with it none.

Each queue starts with 32 slots (`kSlotsOfQueue`). A slot is busy until its
request is answered, also while the coroutine waits. With a fixed number of
slots a queue could stop for ever. Suppose that 32 requests each wait for a
33rd, as requests for a file lock wait for its unlock. The 33rd has no slot to
arrive in, so none of them is ever answered.

So when all slots of a queue are busy, the thread adds one. The library sets no
upper bound, because any bound brings that case back. What bounds the number is
how many requests of that CPU are served at once: beyond the first 32, a queue
has at most one slot more than the most it ever served together. No slot is
taken away before the connection ends.

A larger start would need fewer additions, and costs memory. 31 slots that were
never used took about 120 KiB for each CPU, with buffers of 1 MiB (Linux
6.18.68, 2026-12-27). A slot that was used keeps the memory of its largest
request or reply, so up to 1 MiB with such buffers.

The kernel does not look for a waiting request when a slot is added, only when
one is answered. So the thread has the kernel send a request of its own to the
new slot, in one of two ways:

- `FUSE_NOTIFY_RETRIEVE` of no bytes (`TakeWaitingRequest`). It is the cheap
  one, and needs a regular file that the kernel knows, and a thread fixed to the
  CPU of the queue. The server has a file of its own for that (`OwnFile`), which
  the kernel keeps because an inotify watch holds it. A short process looks it
  up when the server has begun to serve, by a random name that is new for each
  connection. So no name is reserved, but the largest node number is. The
  process goes through a copy of the mount that the server took before it
  answered INIT, so an unmount meanwhile doesn't fail with `EBUSY`. The start
  doesn't wait for the file, whose lookup may itself have to wait for a slot.
  Once it is there, each thread asks again for what waits.
- Otherwise `ustat(2)` with the device number of the mount, which the kernel
  makes a `FUSE_STATFS` of (`OwnRequests`). The server answers it itself. The
  call is made by a short process that shares the server's memory, and not by a
  thread: a server that is killed while it owes itself an answer would never
  end, and the mount would hang.

A request still waits until another is answered if the queue is that of a CPU
which the process may not use, if a limit on threads leaves no room for the
call, or if the process may not use the mount itself (`allow_other`). The first
two are logged. It also does if there is no file and `ustat(2)` is refused, as
by a seccomp filter, which is logged too. Before the server had its own file, it
could still use one that it served just then: two refusals at once are now
worse. The file never comes if `ustat` is refused, and the requests of its
lookup's CPU all wait for others before that lookup has a slot.

**A request stays on one thread.** A coroutine runs only on the thread that
started it, which may be another thread of the CPU than the one whose ring the
request came on. A call that the `BlockingPool` makes runs on another thread,
but its answer comes back through the first thread's `co::Inbox`, and the
coroutine goes on there. The reply goes over the ring of a thread of the same
CPU, and the slot is then that ring's. The kernel needs the CPU to be the same:
a slot belongs to one queue. The program that waits for the reply may have moved
to another CPU meanwhile, which changes nothing here.

### The life of a request

1. The kernel writes the request into a slot and completes its command. The
   thread's `Ring::RunOnce` puts the slot on the thread's list, and the thread
   starts the request's coroutine once it has handled the interrupts that have
   come. One of these for a request on the list has it start cancelled.
2. If the file system asks for it (`ForgetsFirst`), every forget that is on
   `/dev/fuse` is served first ([below](#forgets-and-their-order)).
3. `FileSystemServer` decodes it, and finds the node and the open file that it
   names. A number that the server does not hold is `ESTALE` or `EBADF`, and no
   method is called.
4. The method runs, on the thread that claimed the request, and must not block
   that thread. It awaits io_uring operations, or calls that may block
   (`co::Blocking`): that thread makes those itself when another can serve the
   rest, and else the `BlockingPool` does.
5. The result is checked, recorded and encoded into the slot. After each
   `RunOnce` the thread looks which of its requests have ended, and sends their
   replies with the next one.

### Forgets and their order

A forget says that the kernel has dropped its references to a node. It comes
over `/dev/fuse` and requests come over the ring, so nothing keeps the two in
order. The kernel can queue a forget, then send a request, and the server can
see the request first.

Most file systems do not notice: a node lives a moment longer. It matters where
a forget changes what a later request sees. dircachefs is the example. It keeps
a removed file that is still in use under a hidden name, and removes that name
at the forget. That moves the directory's change time. A program that asks for
the time after the forget would see the old time, and then see it move although
nothing happened.

`ForgetsFirst` is asked before each request, with its header. If it says yes,
the thread first reads and serves every forget that waits on `/dev/fuse`. Then
it waits until the other threads are done with those that they had read, while
its other coroutines run. That costs the request at least one system call. So a
file system says yes only while it has something that a forget would change, and
only for an operation that would show it.

`Forgotten` is where a file system does what follows from a forget. It gets the
nodes that the kernel holds no more, once for each message or for each 64 of a
long one, so it can deal with them together. It is a coroutine and may wait for
the disk. "Served", above, includes its end. So it must not wait for a request,
which may be waiting for it. Without it a node just goes, when its last user has
let go of it.

### Who reads `/dev/fuse`

Every thread does, through its own ring. It waits with a poll that is
`EPOLLEXCLUSIVE`, so the kernel wakes one thread for a message, and then reads
without blocking. The kernel gives each message to one reader, under a lock of
its own, so the server needs none. A thread serves 64 forgets at most before its
requests get a turn. It ends its wait before it makes a call itself, and begins
another before it sleeps.

On 4 CPUs this did as well as one reader while one program made the kernel
forget, and also while four did. A read by the ring itself
(`IORING_OP_READ`) does not work: two rings may wake for one message, and the
one that finds none blocks its thread in the kernel (`fuse_dev_do_read`, Linux
6.18.44).

### Who owns what

The kernel names nodes and open files by number and holds references to them.
`KernelHolds` is the server's side of those references. It keeps a `NodeRef` of
each `Node` with the count of its lookups, and a `unique_ptr` to each
`OpenFile`. A `NodeRef` is shared, for the reason in `fusewire/node_ref.h`: a
lookup may give a node while another thread handles the last forget of it. A
node that is always there, such as the root, belongs to the file system, which
the server only borrows it from. Three rules follow from what the kernel does:

- **Recorded before the reply.** The kernel may forget a node on another thread
  before the coroutine that replied goes on. So a lookup is counted, and an open
  file recorded, before the reply is sent.
- **Refused if the kernel would refuse it.** The kernel drops an entry with, for
  example, an invalid type, and sends no forget. The node would stay for ever.
  The server checks for that and answers `EIO`.
- **Asked for again by number.** An NFS client's handle outlives the node. The
  kernel then looks up `.` of a number that it no longer holds, which goes to
  `FileSystem::LookupId`.

A method gets a `Node &` or an `OpenFile &`, never a number to look up. A node
stays until the coroutine has ended, even if the kernel forgets it meanwhile. An
open file stays until its `Release`, which gets the file back, because closing
may have to wait and a destructor may not.

### Interrupts

A signal to a program that waits becomes a `FUSE_INTERRUPT`, which names the
request but not its CPU. The thread that reads it looks for that number in the
memory of every slot, where the kernel writes it before it sends an interrupt.
So it finds the request also when the slot's thread has not seen it yet, and
tells that thread alone. If no slot has the number, the request was answered,
and nothing is left to do. The thread cancels the request's coroutine: what it
awaits gives `ECANCELED`, and if it returns that, the program gets `EINTR`. A
cancellation asks for an early end and drops nothing. A change that is made has
to be answered as made, so what follows it is `co::Shielded`.

### A file system's own work

A file system may have work that no request asks for, such as a sync at times of
its own choosing, or the end that a signal asks for. It writes that as one
coroutine, `Work`. The first thread runs it beside its requests from the start
to the end of the connection. It waits for descriptors through the ring, and for
requests by a `co::Event`. Other requests run at the same moment, on other
threads. It does not wait until no request is half done: one that hangs would
then stop it for ever.

What it fails with ends the connection, and `Serve` returns that. dircachefs
needs this for a cache whose disk has failed.

### The end

The kernel holds the device open through each slot, so closing it ends nothing.
An unmount ends the connection, and so does writing to its `abort` file.
`Connection::Serve` waits until a ring's thread has seen the end, or for its
`stop` descriptor, and then aborts. It doesn't wait for `/dev/fuse` itself: the
kernel would wake it for each message there, such as a forget. A thread that
fails aborts too, because programs would wait for its queue for ever. The first
thread that sees the end has all of them cancel what they still serve, and the
file system's `Work`. `Serve` returns the first failure, and
without one whether its `stop` or somebody else ended the connection. Somebody
else need not have unmounted: a write to `abort` looks the same. The mount
itself stays: only its owner unmounts it.

Our own abort does not wait for replies that are under way. On Linux 6.18 to
6.18.38 and 6.19 to 7.1.3 the kernel may then end a request twice, and write to
memory that it has freed: it looks without a lock whether the queue has stopped
([formal/README.md](/formal/README.md)). 6.18.39, 7.1.4 and 7.2 have the fix. To
wait would cost each reply something on every kernel, and would not help when an
unmount ends the connection. So whoever has such a kernel should update it to
one of those or later, unless the distribution has put the fix into its own. The
warning at the start says so.

Only the kernel can end a slot's command. So the threads are joined only once
the connection has ended or is about to. If a thread's ring itself fails, the
memory of its slots is leaked on purpose, because the kernel may still write to
it.

### Locks

Coroutines of one thread never run at once, and none holds a lock while it
waits. These locks are shared by threads:

| Lock | Guards | May then take |
| --- | --- | --- |
| `DeviceMessages`, two for each thread | Whether the thread has read a message and still serves it | None |
| `RingServer` | The list of threads | That of a `Queue` |
| `Queue` | The slots of a CPU's queue, their interrupts, and what its threads share (`CpuShare`) | None |
| `KernelHolds`, one for each of 64 parts | The nodes and open files of the connection | None |
| `Connection` | The first failure | None |

A node may be destroyed on any of the threads, by a forget that the thread has
read, and the requests of the thread wait for that. So the destructor of a
`Node` must not block.

## 6. The interface of a file system

`FileSystem` is a concept: a file system is any class whose public methods have
the names, arguments and results that `file_system.h` gives. Each method is a
coroutine for one operation. Its result is the reply, and an error status is the
program's errno. A directory read is a generator, which
stops when the reply is full.

```c++
co::Co<absl::StatusOr<size_t>> Read(const Header &header, OpenFile &file,
                                    const dcfs::ReadRequest &request,
                                    std::span<char> out);
```

`Node` and `OpenFile` are types of the file system's own, which its methods get
as they are, with no cast.

russ, 2026-12-28: "Is it reasonable to use concepts instead of interfaces?"
There were virtual methods before, all pure. What the concept gives:

- **A missing operation costs nothing.** Only `Lookup` and `Getattr` must be
  there. For each other the server knows, when it is compiled, what the kernel
  is to hear. Where that is `ENOSYS` the kernel asks once and never again, which
  a virtual method that refuses cannot bring about: its `ENOSYS` may be a disk's
  own, and becomes `EOPNOTSUPP`.
- **The library can gain an operation** without a change of any file system.
- **A mistake is still an error.** A method with a wrong argument or result does
  not compile. A misspelt name is taken for no method, so a file system lists
  what it means to have: `static_assert(ServesOnly<Hello>({"Lookup", ...}))`.
- **One file system can wrap another** as a template of it, whose methods each
  have a `requires` for the wrapped one's.

The call itself gains little: on the example loopback the two were the same
within the noise (4 CPUs, Linux 6.18). There is no adapter for a file system
that is chosen as the program runs, since a daemon is written for one. A program
that needs it makes a file system that passes the calls on. One virtual call for
each request is left, that of `RingServer` to its `RequestServer`, so that the
ring server is no template.

The methods run on all threads at once, so shared state in a file system needs
its own locks. Lookups in one directory run at the same time too.

Beside its replies a file system may tell the kernel something of its own accord
(`notices.h`). `DropAttributes` has the kernel ask again for a node's
attributes, and `WakePollers` wakes the programs that wait for a file in
`poll(2)`. A notice belongs there only if the kernel carries it out without a
lock that the program of a waiting request can hold. Otherwise the notice and
the reply would wait for each other.

`Caller` says who sent a request. The kernel sends a uid, a gid and a thread id.
Groups, capabilities and the user namespace come from `/proc`, and only until
the reply, since the thread goes on then. Where `/proc` cannot say, the answer
is the safe one: no more than the caller has. Those reads are ordinary system
calls, so a coroutine makes them on the pool.

A cancelled request is one whose program got a signal, which it may handle and
go on. A file system that gives up only for a program that ends asks
`Caller::IsShownKilled`. It asks again before each further step, since the
kernel sends one INTERRUPT for a request and none for a deadly signal that
follows a harmless one.

## 7. The server that was removed

`SessionLoop` read one message at a time from `/dev/fuse`, on one thread. russ,
2026-12-28: "let's remove it now and dircachefs can live on an old pin until
it's ready to switch." `fab61b7` still has it.

It had what dircachefs needs and the ring server does not have: a signal set
that ended it between two requests, work of the daemon's own between requests,
more descriptors to wait for, and `Killed`, which said whether a signal ends the
program that waits. `Caller::IsShownKilled` says that now.

## 8. What the kernel does

The decoder is written by hand. What it is held against is not.

### The table

`kernel/extract` is a static analysis on Clang. It reads the C source of
`fs/fuse`, as the kernel's own build compiles it, and derives:

- each shape of request that the kernel can send, with the opcode, the sizes and
  the conditions;
- that a request is copied whole, to `/dev/fuse` and to the ring
  ([copies.md](/kernel/extract/copies.md)), and where each part of it goes on
  the ring;
- each condition that the kernel puts on a reply, and what follows from it;
- which opcodes the kernel declares.

The result is [table.txt](/kernel/extract/table.txt), generated and checked in.
It has each row once, after the releases that have it (`6.18-6.18.38,6.19-`), so
what a release changed is what starts or ends there.
[releases.h](/kernel/extract/releases.h) gives the distinct tables of the file.
`table_check_test` fails when it is not what the kernels give, byte for byte.

The table is x86-64's. The analysis reads a kernel that is compiled for any
architecture, as "the developer of a fuse library using fusewire will need to
implement" what is specific to one (russ, 2026-12-28). The number of an error,
a flag of an open or the size of a page is in a row by its name, and its `value`
row has the number. The oldest and the newest release are also analysed for
arm64 and for 32-bit big-endian MIPS, and
[architectures.txt](/kernel/extract/architectures.txt) has the rows that differ:
none on arm64, and on MIPS such numbers and what 32 bits change.

**It fails, and does not guess.** There is no table while the analysis cannot
derive all of it: the build fails with each place that it could not follow, and
why. Then the analysis is taught to follow it (russ, 2026-12-28: "Future
refusals will need to get missing features implemented in the extractor so it
doesn't refuse"). So the rows of an opcode are all of its shapes. Each kind of C
that the analysis knows is listed (`kinds.cc`), and a function with another kind
is not derived.

**What a person read is marked.** Some facts are in functions that the analysis
does not follow. They are in
[user_memory_read.txt](/kernel/extract/user_memory_read.txt) and
[reply_rules_read.txt](/kernel/extract/reply_rules_read.txt), each with a digest
of the text that was read. When a kernel changes that text, the build fails
until somebody reads it again. The header of the table lists what is taken for
granted. The lists are to shrink: russ wants the analysis "to be complete, and
as future-proof as possible" (2026-12-28).

### The running kernels

The source says what a kernel can send. Tests in guests say what it does:

- `kernel/facts` has tests of the behaviour that fusewire and dircachefs rely
  on, such as when an interrupt is sent. A comment in the code names the test
  that holds its claim, after `Pinned:`.
- `kernel/observed` has the shapes of the requests that the kernels were seen to
  send over `/dev/fuse`. A test checks that the table explains each one. This
  audits the analysis by something that shares no code with it.

## 9. How it is known to be right

| Claim | Evidence | Limit |
| --- | --- | --- |
| The table is what the kernels' source says | `table_check_test`, and a build that fails in place of a guess | What the table's header takes for granted |
| The table misses no shape that was seen | `observed_check_test` | Requests that the scenario makes, over `/dev/fuse` |
| The decoder accepts and refuses as the table says | A proof for each of 41 opcodes, for the device and for the ring | Messages of any length. What `memchr`, `memcpy` and `operator new` do is taken for granted |
| No opcode is served without a proof | `shapes_test`; [unproved.txt](/proofs/unproved.txt) is empty | |
| Reply headers, INIT and directory entries are what the kernels take | Proofs of the encoders | A field that is only copied is a unit test's |
| The proofs can fail | A planted mistake that the tool must find, for each kind | The kinds that were thought of |
| The ring's splitting is as decoded | `ring_split_test` against the table's `ring` rows | |
| The ring server works with a real kernel | `ring_connection_test`, `held_nodes_test` in guests with 6.18 and 7.3 | The cases that were written |
| Threads, slots, interrupts, forgets and the end go right in every order | [Models](/formal/README.md) in TLA+, each shown to find mistakes that are planted | 2 threads, 3 requests; nothing compares a model with the code |
| No coroutine of a ring thread computes for long | [`bounded_work_test`](/examples/loopback/BUILD.bazel) proves it of the loopback's optimized code; [`request_work_test`](/fusewire/request_work_test.cc) counts the work of a message with many forgets | The lines of [work.txt](/fusewire/work.txt), and of ringwork's, are taken for granted |
| A request does not get dearer unseen | [`instruction_counts_test`](/fusewire/instruction_counts_test.cc) counts fusewire's own instructions for 12 kinds of request | Not the kernel's, and not the time |
| Requests for different files share no memory in fusewire | [`shared_memory_test`](/fusewire/shared_memory_test.cc) compares every load and store of 14 pairs of requests | One order at a time, and not the loop around the ring or the kernel. Files whose numbers fall into one part of the node table share its lock |
| The tests reach the code | CI's `coverage`, with a floor that only rises | `fusewire/` and `kernel/` only |

The proofs are of functions without threads. **No proof is of the concurrency of
the ring server.** The models are of its design. That the code does what they
say rests on review, on guest tests of single cases and on the lock annotations
that Clang checks.

CI runs everything with the address and undefined-behaviour sanitizers too,
except the proofs and what needs Clang's libraries. It has no run with the
thread sanitizer.

## 10. The projects around it

```text
  dircachefs     fsgauntlet's suites     refold (planned)
        \               |                /
                    fusewire
                   /        \
             ringwork -----> bedrock
```

| Project | What fusewire takes from it, or gives to it |
| --- | --- |
| [bedrock](https://github.com/eatnumber1/bedrock) | System calls, statuses, threads, the compiler, the lint, the proof rules, the guests and their kernels, the shared rules |
| [ringwork](https://github.com/eatnumber1/ringwork) | Coroutines, the ring of a thread, the pool, cancellation |
| [dircachefs](https://github.com/eatnumber1/dircachefs) | Uses the removed loop, from an older commit, the decoder and the lists of facts. It has to say how it meets each reply rule of the table. Gives fusewire's own build the kernels to analyse and Clang's libraries |
| [fsgauntlet](https://github.com/eatnumber1/fsgauntlet) | Gives the rule for a guest test of a file system, and the suites, which run here on `//examples/loopback`. Runs them itself on the loopback of the commit that it pins |
| [refold](https://github.com/eatnumber1/refold) | Plans a read-only daemon on fusewire, and lists what it lacks |
| groundrules | Part of bedrock since 2026-12-28 |

dircachefs and fsgauntlet depend on fusewire, and fusewire's build on them. That
is no cycle for a user: both are dev dependencies, and a project that uses
fusewire gets neither. For fusewire it means that each pin names an older commit
of the other. The analysed kernels and the guests' kernels are bedrock's.

What is useful to more than one project goes to bedrock. What knows about FUSE
stays here.

A change of an interface here reaches a project only when it moves its pin. So
an interface can change in one commit, without a period in which both forms
work.

### Kernels

The minimum is 6.18 (russ, 2026-12-30: "move fuse wires minimum to 6.18 as
well"). It is a long-term kernel. 6.14, the first with the ring, to 6.17 get no
more fixes. `RequireKernelRing` refuses an older one, and nothing here handles
what only those do.

Each stable release since 6.18 is analysed, and the checks of the decoder, of
the ring's splitting and of the replies go over the table of every one.
6.12.122, 6.18.68 and 7.3.9 are tested in guests, the ring on the last two. The
tests of the kernels themselves still cover 6.12, which the library does not
support.

To add a kernel or move to a later release:

1. Move the pins: the header here, and bedrock's, whose list of releases
   (`bedrock/third_party/linux/releases.txt`) and guests' kernels come with it.
2. Build the rows. Read again each function whose digest changed. Where fs/fuse
   gives a followed object, or a file, to a function of the kernel that
   `kernel/extract/kernel_functions.cc` does not have, or has with another
   header or type, the build of that release's rows fails and names the
   function. Read its source in that release, with each that it gives the object
   to, and add its row.
3. Regenerate the table with `bazel run //kernel/rows:table_regen`, and read the
   difference. A new opcode is an `op` row that starts at that release.
4. Run the guest tests. A fact that no longer holds fails by its name.

## 11. What is missing

### Before dircachefs can move to the ring

dircachefs will be the first real user. Its move is planned and has not started.
What the ring server lacks for it is not all known until it is tried. These are
the differences that the code shows:

- **Threads.** Its state is written for one thread, and a file system's methods
  run on 8 for each CPU. It gets its locks first.
- **Notices that take locks.** They need a queue, and a thread that serves no
  request to send them. This is to be built when a file system needs one.

### For any file system but dcfs

- **Names.** `fuse_wire` and other older parts are in the namespace `dcfs`, and
  `kFuseMountType` is `fuse.dcfs`. The ring server's interface shows `dcfs`
  types to its users.
- **The mount.** `Connection` takes a mount that the caller made. The library
  has the data of the `mount(2)`, and no call that opens, mounts and starts.
- **Synchronous INIT.** Nothing here asks for it (`FUSE_DEV_IOC_SYNC_INIT`).
  Whoever adds that asks only where `SyncInitIsSafe` is true, and a test fails
  if it asks elsewhere. In the other releases a mounter that is killed can be
  freed while its request is still read or written. The claims about
  `fuse_copy_out_args` in `kernel/claims` take for granted that this does not
  happen, and no test holds that yet.
- **Root.** `ConnectionAbort::Open` mounts fusectl for itself, which takes
  `CAP_SYS_ADMIN` in the initial user namespace. dcfs runs as root. refold is to
  run as any user, and cannot use the ring server as it is.
- **Open flags.** The reply to an open carries passthrough, "no flush", direct
  I/O and a directory's kept listing. It does not carry `FOPEN_KEEP_CACHE` for a
  file, which refold wants.

### In the ring server

- **The locks of `KernelHolds`.** Almost every request takes one of the 64 that
  its nodes have. On 4 CPUs a server without any table was at most 5% faster.
  What they cost with many CPUs is not measured.
- **Work that grows with the slots.** A thread that reads an interrupt looks at
  every slot of every thread, and reads up to 64 interrupts before its other
  requests get a turn. `work.txt` takes that for granted. An index of the
  requests has to find one that its slot's thread has not seen yet, so it needs
  a change of the model too. A thread also looks at each of its own slots for
  each interrupt (`Lane::HandleInterrupts`). That is in no coroutine, so
  `bounded_work_test` does not see it.
- **A lost interrupt.** The work on dircachefs reports a fault in the kernel by
  which an interrupt can be lost. The program then waits for the whole of its
  request. No test here shows it.
- **Requests that wait though a slot is free**, for a CPU or a mount that the
  process may not use, or at a limit on threads
  ([section 5](#threads-queues-and-slots)).
- **`ustat(2)` is not in every architecture.** arm64 and riscv lack it, so
  another call has to take its place there.

### In the table

The next facts to derive are whether a request can be interrupted and gets a
reply, what a reply obliges the kernel to send later, what follows an `ENOSYS`,
the INIT flags, and the locks that are held while a request waits. The
obligations are the kernel's side of what `KernelHolds` keeps, so a change of
`Entry`, `Opened`, `Created` or `KernelHolds` should wait for them or be agreed
with whoever derives them.

### In what is proven of the kernel

The claims in `kernel/claims` about an answer take these for granted of other
functions of the kernel. Each is a claim to write.

- **No two requests that wait for an answer have one number.** Until then, that
  an answer ends the request it finds does not say that the daemon meant that
  one.
- **A request is in the table before the daemon has its number**, in the list
  for that number. This is of `fuse_dev_do_read`.
- **`fuse_copy_one` gives no `ENOENT` for a header**, and the callers of
  `fuse_dev_do_write` give it a copy that has no request yet.
- **An entry of the ring keeps its queue** once it has one, each request in the
  table of a queue has an entry there, and the lock of the queue keeps it so
  until a commit has read it.
- **The table of a device stays** until the device is freed, and who moves a
  request from list to list holds the lock of the device.

The claims about what a system call writes to its caller's memory take these for
granted. They are of `FS_IOC_GETVERSION` and `FS_IOC_GETFSLABEL` on ext4, XFS
and btrfs, and of `FS_IOC_GETFSUUID`, `statx`, `fstat`, `fstatat`, `fstatfs`,
`readlinkat`, `getxattr`, `fgetxattr` and `getdents64` on any file system.
bedrock's proofs about its own calls rest on them.

- **Which bytes `getdents64` sets** is not claimed: only that it writes within
  the caller's buffer, and gives an error or at most how much there is. Nobody
  needs more yet. That each byte of its answer is set, but for the padding after
  a name, has no proof: the solver has no answer for one step of its loop, that
  a further name leaves each byte of the records before it as it was. To do when
  somebody needs it: a claim about each store of `filldir64` alone.
- **A file system that lists a directory** gives names only to the function that
  it is given, changes nothing else of its context but the position, and gives 0
  or an error. To do: a claim about `iterate_shared` of ext4, XFS and btrfs, on
  6.18 and 7.4; then the others.
- **Each release between 6.18 and 7.4.** Those two are proven. Between them the
  handler of ext4 has 43 other programs and that of btrfs 58, as each has all
  its commands, and each release may add one. To do: a program of the two
  commands alone, of which the releases have few. Open: can the cut be checked
  and not trusted, so that it is known that the `switch` of the whole handler
  goes to that code for that command? If not, a proof for each.
- **A file has the table of its file system, and keeps it.** The six tables are
  claimed to have the handler. Of ext4 and the files of `fs` that make an inode
  and open a file, `//kernel/stores` shows which functions store `i_fop` by its
  type, nine, and `f_op`, three. To do: that no store through an address of
  another kind reaches them, as one made of a number, by a step that varies or
  from bytes, which its `BUILD.bazel` names; what each of the nine and the three
  stores; and the same of XFS and btrfs.
- **`fdget` gives an open file or none**, and what `ioctl(2)` calls beside the
  handler, as a security module, writes nothing to the caller's memory. To do:
  a claim about each.
- **A function that is not given the caller's memory writes nothing there**, and
  answers 0 or an error. This is proven of `vfs_getattr`, `vfs_statx`,
  `vfs_statx_fd`, `vfs_fstat`, `vfs_fstatat`, `vfs_statfs`, `fd_statfs`, the
  `getattr` of ext4, XFS and btrfs, and `import_xattr_name`. To do, in this
  order: the `statfs` of ext4, XFS and btrfs; what those call outside their own
  file, as `fdget_raw`, `bdev_statx`, `filename_lookup` and what listens to a
  tracepoint; the `getattr` of an encrypted link of ext4; and the file systems
  that are left.
- **A kernel whose block layer encrypts is not covered** in ext4's `getattr`, up
  to Linux 7.2. With `CONFIG_FS_ENCRYPTION_INLINE_CRYPT`, to answer for
  `STATX_DIOALIGN` it may set up the key of an encrypted file
  (`fscrypt_dio_supported`), which reads an attribute and looks for a key. Our
  guests' kernels are built without it. Linux 7.3 no longer asks. To do: the
  claim about `ext4_getattr` on 6.18 in that configuration.
- **A program of 32 bits is not covered.** With `CONFIG_COMPAT`, which our
  guests' kernels are built without, its `ioctl`, `fstat`, `fstatat` and
  `fstatfs` come in by functions of their own (`COMPAT_SYSCALL_DEFINE`), ask the
  `compat_ioctl` of a file and not its `unlocked_ioctl`, and write smaller
  structs. To do, if a user of bedrock's calls has 32 bits: a claim about each
  of these, and about the `compat_ioctl` of ext4, XFS and btrfs.
- **A hook of a security module gives 0 or any error**, and writes nothing to
  the caller's memory. No claim says which error. `security.c`, which asks each
  module in turn, is proven to answer so if each module does, for 11 of the
  hooks on the way of these calls. So are AppArmor's functions for four of them,
  `capable`, `file_permission`, `inode_getattr` and `ptrace_access_check`, which
  are all that it has, if four things hold that are to do: what writes the log
  (`common_lsm_audit`, and the functions of AppArmor that it calls) writes
  nothing to the caller's memory and changes nothing of what it is told of;
  `aa_path_name` and `aa_sock_file_perm` give 0 or an error and write nothing
  there; `aa_get_buffer`, `aa_put_buffer` and its functions about labels and
  rules, as `aa_label_merge`, `aa_put_label` and `aa_dfa_match`, write nothing
  there; and who asks for a capability asks for one that there is. So are
  SELinux's functions for all 11, if five things hold that are to do: each
  function of its `avc.c` and `avc.h` that they call writes nothing to the
  caller's memory, and gives 0 or an error where it decides;
  `inode_doinit_with_dentry` writes nothing there; `printk` writes nothing
  there; what SELinux knows of a task or an inode is there, in memory that is
  never the caller's; and of the directories that a new task asked for last, the
  place of the last is one of the list. So are Smack's for the seven that it
  has, of a kernel without `CONFIG_SECURITY_SMACK_BRINGUP`, if `smack_log`
  writes nothing there, and the functions that look for a rule or a privilege
  only read. With that option its `ptrace_access_check` may give a number above
  0, which the kernel takes for a refusal. So are those of commoncap.c, which each
  kernel has, and of Yama and SafeSetID, if `report_access` and
  `setid_policy_lookup` write nothing there, nor do `ns_capable`, which asks the
  modules again, and who listens to the tracepoint `cap_capable`. To do: a claim
  about each of those, and about the functions of Landlock and TOMOYO; one that
  the list of a hook has only those; and the same for the other hooks that are
  come to when a name is looked up or a file is closed:
  `inode_alloc_security`, and `d_instantiate`, `task_to_inode` and
  `file_release`, which answer nothing. Our guests' kernels are built with none
  of the modules, so the claims are about a kernel that has each
  (`kernel/rows/modules.config`). **No BPF program is attached to such a hook**:
  one that root attaches may write to the caller's memory
  (`bpf_probe_write_user`), so of a kernel with one nothing is claimed.
- **A file system gives no more of an attribute than there is room for**, if it
  is asked with room, which may be a part of more, or for no bytes: who is asked
  for some and is given no room may answer more, as ext4 does. `vfs_getxattr` is
  proven to answer so if the handler does, and to ask it only so. `do_get_acl`
  is proven to answer so if `__get_acl` gives a list of less than 2^31 entries
  that is no part of the room. So are the handlers of ext4 and btrfs, for any
  disk. That of XFS is, too, if `xfs_attr_rmtval_get` writes only as many bytes
  of the room as the value has, and, before 6.18.61, if no value on the disk has
  2^31 bytes or more. Of a disk with one, those write past the room, and so what
  is proven of `getxattr` does not hold there; only who asks for no bytes is
  safe, and may be given any number. Upstream's 0643549ffeca and 15ccd92a782a
  mend that. XFS takes the size for an int, so nothing is claimed of who asks it
  with 2^31 or more. To do: a claim about `xfs_attr_rmtval_get`, about
  `__get_acl`, and about each other handler with a `get`: those of 9p, AFS,
  bpffs, Ceph, eCryptfs, EROFS, ext2, F2FS, FUSE, GFS2, HFS, HFS+, JFFS2, JFS,
  kernfs, NFS, both NTFS, OCFS2, OrangeFS, overlayfs, pidfs, SMB, sockfs,
  SquashFS, tmpfs and UBIFS.
- **`getxattr` of a name asks `vfs_getxattr` and `do_get_acl` only with room, or
  for no bytes**, as `fgetxattr` of an open file is proven to. To do: the same
  for `filename_getxattr`, which asks again after ESTALE. After the `kvfree` of
  one try bedrock's prover knows no object, so not the next one's either.
- **A security module that is asked for an attribute** gives its length, with as
  many bytes if it is asked for them, or an error. This is proven of
  `commoncap.c`, which each kernel has, and of `security.c`, which asks each
  module in turn, if each does so and frees nothing that its caller has. To do:
  a claim about the hook `inode_getsecurity` of SELinux and of Smack, which are
  all others.
- **`vfs_getxattr_alloc` gives an error, or as many bytes as it says.** The
  proof about `commoncap.c` rests on it. To do: a claim about it.
- **`kvzalloc` gives nothing, or an object of its own of the size that it is
  asked for**, and nobody else ends that. To do: a claim about `mm/slub.c` and
  `mm/vmalloc.c`. It is one of zeros, too, so of what a handler leaves unset the
  caller gets a 0. No claim rests on that.
- **Only `super_set_uuid` stores how long the identity of a file system is.** It
  is proven to store at most 16. To do: who stores `s_uuid_len` (bedrock's
  `who_stores_test`).
- **A link that has a `readlink` of its own** sets what it answers, as others
  do. This is proven of the links of `/proc` to files and to namespaces, and of
  a link whose inode could not be read, which only gives `EIO`. To do:
  `afs_readlink` and AppArmor's `policy_readlink`, which are all others. Our
  guests' kernels are built with neither, so a proof needs another
  configuration. That each link of `/proc` has one of the two is for who stores
  `i_op` (bedrock's `who_stores_test`).
- **`d_path` gives an error, or a text that ends where its buffer does**, and
  each `proc_get_link` gives 0 or an error. To do: a claim about each, in
  `fs/d_path.c` and `fs/proc`.
- **`strnlen` gives at most the size that it is given.** To do: a claim about
  `lib/string.c`.
- **What a handler calls writes nothing to the caller's memory**, but for
  `copy_to_user` and `put_user`. To do: a claim about each function that it
  calls for these two commands.
- **`copy_to_user` and `put_user` write only the bytes that they are asked
  for**, and say how many they did not. This stays assumed: it is assembly with
  tables of exceptions.
- **`copy_to_user` copies nothing if it is asked for more than `INT_MAX`
  bytes**, as `check_copy_size` refuses those. To do: a claim about it, in
  `include/linux/ucopysize.h`.
- **The entry of a system call hands the registers over as the C has them**, and
  a check of `lib/usercopy.c` that finds a fault does not return. These stay
  assumed too.

## 12. The order of the work

russ agreed to this order on 2026-12-28. It puts first what the first user
needs. Step 4 was then done first.

1. Give the ring server a model, and let a request about a directory be served
   however many wait. These are easier while nothing depends on the ring server.
2. Done on 2026-12-28: move fsgauntlet's example into this repository, written
   anew for the ring. It is a small file system with real test suites, so it
   shows what is missing before dircachefs meets it. It also gives the ring
   server the tests of xfstests and the others.
3. Move dircachefs, and measure the lock of `KernelHolds` with it.
4. Done on 2026-12-28: remove the loop and what only it used, and with it the
   library's support of Linux 6.12.
5. Rename what is left of `dcfs` to `fusewire`, in one change.
6. Lift what stops refold: a mount type of its own, a server without root, and
   the open flags.

### Speed

fusewire is to be the fastest FUSE library there is.
[`//bench:loopback_bench`](/bench/loopback_bench.cc) shows how far it is, on the
example's mount beside one by libfuse. This order was agreed on 2026-12-28 too,
and goes on beside the one above:

1. Done on 2026-12-28: let the table of `KernelHolds` grow without stopping the
   threads for long.
2. Make creates and 4 KiB reads at least as fast as libfuse's.
3. **Zero copy** of what a program reads and writes, from Linux 7.3 on: below.
4. **Passthrough**, with which the kernel itself reads and writes the backing
   file: below.

The example uses each of the two when it is there. The benchmark measures it
with and without passthrough.

### Calls that block

A create, an unlink and some lookups may wait for the disk. If a ring's thread
had the pool make the call, and waited for its answer, that would be four
switches for one request on one CPU, where libfuse has two.

So each CPU has 8 ring threads, bound to it, each with a ring of its own and
slots of the CPU's queue (russ, 2026-12-30: "it looks like the stealing approach
is the way I want to go"). A thread makes the blocking call of its request
itself, and another one steals what is left. The ring's threads so are the pool
of threads for what blocks.

![The threads of one CPU, their list, and the five steps of a request that may
block](docs/ring_threads.svg)

The kernel ties an empty slot to the thread that sent its last reply. A request
that comes to it can be taken by no other, so a thread must have no empty slot
while it sleeps in a call. What has come already is in the server's memory, and
any thread may serve it. Any may also send a reply, over its own ring, and the
slot is then that ring's (`fuse_uring_commit_fetch`).

1. The CPU has one list, under a lock, of all requests that haven't started,
   all replies that aren't sent, and the no-ops of step 2. A thread that runs
   puts there what has come to its ring, claims one request, serves it, and
   claims the next. So it never keeps more than the request that it is at.
2. When a request reaches `co::Blocking`, the thread fills its empty slots with
   no-ops: it has the kernel ask the server for something
   (`FUSE_NOTIFY_RETRIEVE`), and doesn't answer yet. This is russ's idea: "Can
   we fill the ring instead with no-op requests to ourselves?" A batch of
   `stat`s never gets here, and stays on one thread.
3. It wakes a thread that sleeps, just in case, and makes the call. It wakes
   none if another one runs already, or was woken and hasn't run yet, or if the
   list is empty and a thread outside a call has an empty slot.
4. If the call sleeps, the woken thread steals what is on the list. If it
   doesn't, the first mostly claims the rest itself. The next thread follows the
   same rules, so while there is work on the list, some thread will look at it.
5. A thread that finds no request left leaves the finished replies to one that
   runs, if there is one, and sleeps. Else the slots would be split, and so
   would the batches: the kernel gives a request to the slot that was freed
   last. Replies are left so once at most, and the next thread that finishes
   sends them. Else two threads that messages of `/dev/fuse` keep awake could
   leave them to each other for ever.
6. A no-op is answered when no thread outside a call has an empty slot. Only if
   there is no such no-op is a slot added. One is answered too when a request
   waited for a slot: a thread that has sent replies looks whether their slots
   got one at once, and again as long as they do. Else the no-ops of old calls
   would keep the slots, and so the batches, few. Both lesser rules were built
   and rejected: with no such look, 32 `stat`s took 15% longer than with the
   pool, with twice the switches, and with one look only, 64 creates took 10%
   longer than with this rule.

How a thread knows whether another one runs: each has a state beside the list,
under the same lock. It runs, waits or is in a call. Who wakes a thread sets its
state to "runs" first, so that the next one sees it and sends no second wake. A
thread looks at the list and says that it waits under one lock, so no wake is
lost. One that blocks outside `co::Blocking` still counts as running, which is
why every call that may block goes through that.

A thread waits for messages of `/dev/fuse` only while it is in no call. If one
has woken it and it is about to make a call, it leaves the reading to another,
as it does with a request. But a message brings no slot, so step 6 holds as if
the list were empty. A thread reads once each time that it wakes. If there is
more, it sends its replies first and then wakes itself: with messages that keep
coming, they would else never be sent. That it wakes itself, only the model
shows (the step `End` of `formal/cpu_ring.tla`, with the mistake "do not wake
itself to read"). No test does: the order in which it matters is the kernel's to
make, and in all that we could run, the thread's next look found the message
anyway. An interrupt also finds a request that is still on the list, which then
ends once it waits.

The call goes to the shared pool if it would leave no thread of the
CPU outside a call, or if the thread still waits for an answer of that pool. So
it doesn't matter which calls never return: each keeps a thread, and the last
one uses the pool. What computes for long goes to the shared pool too, whose
threads aren't bound. A request that has started never changes its thread, file
systems see no difference, and there is no timer and no new knob.

**How fast it is.** The server as built, beside the one before, whose pool made
each call. Medians of 30 rounds in a guest with Linux 7.3 and 4 CPUs, in
microseconds, without zero copy (2027-01-01). The machine had other work too, so
what counts is each round's own comparison, in which the three took turns. The
rounds were half in the one order and half in the other:

| | With the pool | Stealing | libfuse | Stealing to the pool | Rounds faster |
| --- | --- | --- | --- | --- | --- |
| Create, 1 at once | 556 | 520 | 392 | 0.92 | 25 of 30 |
| Create, 4 at once | 250 | 204 | 149 | 0.78 | 23 of 30 |
| Create, 16 at once | 198 | 187 | 119 | 0.94 | 19 of 30 |
| Create, 64 at once | 137 | 135 | 106 | 0.98 | 16 of 30 |
| `stat`, 32 at once | 15.8 | 16.4 | 14.0 | 1.06 | 11 of 30 |

The last two are within the noise: one of the two orders said the opposite.

It was chosen by prototypes. The first form of this handed a thread's work over
before each call, instead of having it on the list always. This is a prototype
of that form on zeniba, in a guest with Linux 7.3 and 4 CPUs, with 32 slots for
a CPU at first, as today. Medians of nine rounds, in microseconds. A create is
one with its close and unlink, each program in a directory of its own. libfuse
switches to the caller's user, as fusewire does:

| | Today | Handing over | libfuse | Rounds slower than today |
| --- | --- | --- | --- | --- |
| Create, 1 at once | 463 | 378 | 311 | 0 of 9 |
| Create, 4 at once | 140 | 108 | 98 | 0 of 9 |
| Create, 16 at once | 103 | 93 | 71 | 0 of 9 |
| Create, 64 at once | 89 | 76 | 65 | 0 of 9 |
| `stat`, 32 at once | 10.2 | 9.9 | 8.9 | 3 of 9 |

Stealing took 0.4 to 2.9% longer than that in five rounds, which is close to the
noise, and is simpler: nothing is handed over or taken back. With 4 slots `stat`
was 8% slower than today, as a CPU had 8 requests at a time.

A profile at 16 creates at once, after the prototype's own code was cut by a
quarter, says where the time goes: 97 us for each, and 79 with libfuse. The CPUs
are never idle. About half of the difference is fusewire's own code, 59,000
instructions against 11,500. The other half is the kernel's work for the
server, mostly what it costs that a slow call holds up nobody: more system
calls, no-ops, wakes and switches. libfuse just blocks. Its example answers a
FLUSH for each create, which the example here never gets, so the true difference
is a little larger.

Where stealing still loses to libfuse was counted on 2027-01-01, in a guest with
Linux 7.3 and 4 CPUs, without zero copy. One traced run each, for each create
with its close and unlink, and for each `stat`. Tracing makes the times longer:

| | Create, 1 at once | libfuse | `stat`, 32 at once | libfuse |
| --- | --- | --- | --- | --- |
| Requests | 14.1 | 15.0 | 3 | 3 |
| The server's CPU time, us | 683 | 372 | 48.6 | 43.4 |
| Its threads slept | 14.3 | 15.0 | 0.19 | 0.61 |
| Its threads were preempted | 6.4 | 0 | 0.85 | 0.15 |
| Its system calls | 88.5 | 57.0 | 6.07 | 5.77 |
| `io_uring_enter` among them | 32.1 | 14.0 | 1.06 | 0.75 |

What was tried on that, as rough prototypes:

- **A create's two closes** go from the example to a thread of a pool
  (`Closer`), as the last close of a deleted file may take long. Made in place,
  they save 10% of a create (44 rounds in two boots), but hold up the thread's
  other requests. Made by the thread after the reply, as a call that another
  thread covers, they save nothing: 1.005 of the time with 1 create at once,
  0.98 with 16 and 0.98 with 32 `stat`s, all within the noise. To fill the slots
  for each close costs what the pool's thread does.
- **The look for a request that waited for a slot** (step 6) is 16 of the
  `io_uring_enter`s of a create. Without it a create took 8% less time in one
  boot and no less in another, and 32 `stat`s 8 to 10% more, with 1.7 times the
  switches. To look less often after looks that found nothing gained nothing.
- **Calls that go to the pool** are not it: both blocking calls of a create that
  reach the server were made by its own threads, each time.
- **`stat`** has no single cause that was found.

A create took 1.3 to 1.4 times as long as libfuse's. With the closes in place
and without the look it took 1.15 times as long, in one boot, and each of the
two was part of that. What stays was not split. Known parts of it are the
`unlinkat`, which the kernel gives to a thread of its own, with two wakes, and
the no-ops before each of the two blocking calls.

One thing that the prototype of the closes got wrong: requests may come while a
thread fills its slots, and `RunOnce` does not tell of them again. So whoever
has a thread call from outside `StartArrived` has to start them before the
thread waits, also if the call then went to the pool. Else they wait for ever.

A TLA+ model of stealing, with calls that may never return, shows that nothing
is tied to a thread in a call, that one thread stays out of calls, and that each
request is answered unless its own call doesn't return. TLC went through 3
threads with 2 programs and 2 threads with 3, where the requests of one program
may block. With two such programs it did not finish. It also has the messages of
`/dev/fuse`, interrupts and the end, in smaller cases
([formal/README.md](formal/README.md#what-is-not-modelled)).

**With zero copy** the threads of a queue share its pool of buffers, which the
kernel knows by its address. But the pages of a request are in the table of the
ring that it came to, and the kernel takes them out of the table of the ring
that the reply comes from (`fs/fuse/dev_uring.c:zero_copy_unregister`, Linux
v7.3). So the thread that such a request comes to serves it and answers it, and
neither goes on the list. A thread that finds one as it fills its slots makes no
call itself: the pool makes it. Each slot has the same place in the tables of
all the threads' rings, for it may come to any of them. A table takes 8 bytes
for each place, which is 32 KiB for each thread with buffers of 1 MiB.

**Not chosen.**

- **One thread that makes the calls.** A slow disk then holds up all requests of
  that CPU: beside a busy disk the longest `stat` took 15.6 ms, instead of 1.2.
- **Threads with one slot each.** They need no no-ops, but answer one request
  with each system call: 28 to 37% slower at `stat`.
- **No filling.** With several slots, new requests came to those of the blocked
  thread, and waited with it. Blocking only when all slots are busy is safe, but
  they rarely are.
- **A wake only if the call sleeps,** by a thread of very low priority that gets
  the CPU then. It saves nearly all wakes with many programs, but a create took
  1 to 8% longer, and on a busy CPU the wake came up to 7 ms late.
- **Requests that seldom block first,** and the others after them: no gain, also
  with creates and `stat`s together.
- **A look at the ring before each claim.** The programs share the CPU with the
  thread, so hardly anything comes while it runs: no gain. Without
  `IORING_SETUP_DEFER_TASKRUN`, where the look takes no system call, a create
  took up to 9% longer.
- **One system call to send the replies and wait.** It halves the calls with one
  program and gains no time, and `stat` took 25% longer: more slots stay filled
  with no-ops.
- **The pool's thread goes on with the request,** and answers over a ring of its
  own. The request's coroutine then changes its thread, so interrupts, zero copy
  and what a `Lane` keeps have to follow it. russ, 2026-12-29: "It's a lot of
  complexity and has some real tradeoffs."
- **A kernel's thread that has the slots** (`IORING_SETUP_SQPOLL`): twice as
  slow with one program.
- **One way with few requests and another with many,** and **a change of the
  kernel** that takes slots back. russ, 2026-12-29: "Don't make it load
  dependent and let's not do a kernel patch".

### Zero copy

Built, and tested on Linux 7.3, but its speed is not measured yet. What this
says of the kernel is from reading Linux v7.3 (`fs/fuse/dev_uring.c`, protocol
7.46).

For a READ or WRITE of a file that was opened with `FOPEN_IO_URING_ZERO_COPY`
the kernel puts the pages themselves into the ring's table of registered
buffers. The server has its backing file read into them or written from them
(`IORING_OP_READ_FIXED`, `IORING_OP_WRITE_FIXED`), and sees no byte. Each
request says whether it is one of these (`FUSE_URING_ENT_ZERO_COPY`).

**When.** The file system takes transfers, as below, the kernel makes a queue
for zero copy when it is asked to, which takes Linux 7.3 and `CAP_SYS_ADMIN`,
and the server can reserve the addresses that "The payloads" speaks of. The
largest write must also be no smaller than the pages of a request: the kernel
cuts the pool into buffers of its own size, and only then does the server know
it. Else everything is copied, and a line of the log says why. Nobody configures
it. The server asks before a queue gets its slots, because one that is made for
zero copy takes no slot without a pool.

**The interface.** `Read` and `Write` have two forms, and nothing else names
zero copy (russ, 2026-12-29: "can we make the filesystem API simply have a
data-providing and tag-providing form? If you use the tag-providing form it uses
zerocopy"). A file system that makes its data, or looks at it, takes the data.
One whose data is in files takes a transfer, and says which file:

    co::Co<absl::StatusOr<size_t>> Read(
        const Header &, OpenFile &, const dcfs::ReadRequest &,
        fusewire::ReadTransfer out);  // co_await out.ReadFrom(file, offset)
    co::Co<absl::StatusOr<uint32_t>> Write(
        const Header &, OpenFile &, const dcfs::WriteRequest &,
        fusewire::WriteTransfer data);  // co_await data.WriteTo(file, offset)

It never sees whether the data was copied. fusewire asks for zero copy at each
open that gives a file transfers and names no backing file. A file system may
have both forms, and then says at each open which of them the file gets
(`Opened::by_transfer`): the kernel wants to know there, and for reads and
writes together (russ, 2026-12-29: "let's keep it visible to the filesystem so
it can choose per file what to do"). A transfer is good until the method ends,
and only on its thread: pages are a place in the table of that thread's ring, so
the pool cannot use them.

**The payloads.** The kernel does this only for a queue whose slots share one
pool of buffers. A request with a payload that is still copied, which is almost
each other request, takes a buffer of the pool until its reply. If none is free
it waits in the kernel, where the server cannot see it. So a small pool would
undo what "Threads, queues and slots" says: that a request is served however
many wait. A pool cannot grow, but it may be a range of addresses of which only
a part has memory. Each queue reserves the most that the kernel takes, just
below 4 GiB, which is 4095 buffers of 1 MiB. The kernel takes the lowest free
buffer, so only as many get memory as were in use at once. The slots then need
no payload of their own. The range is mapped with `MAP_NORESERVE`, as the kernel
otherwise refuses more than the computer's memory. A limit on the process's
addresses, or strict accounting of memory, can still refuse it. The pool is
given to the kernel by its address and not as a registered buffer, since that
would give all of it memory.

A READ whose data is in pages has no buffer, and says that its buffer is at the
start of the pool, as the request that has the first one does. So its slot gives
the method no room for a reply. Other requests with nothing to copy say the same
(`fuse_uring_req_has_copyable_payload`), and have no payload in their reply
either.

**The limit.** Slots are added as now, but no more than 4095 for a queue, nor
more than the 16384 places of a ring's table for all queues of a thread. There
are then never more slots than buffers, so a request that has a slot has a
buffer too. More requests than that wait until one of them ends, and the log
says so once. A thread with more queues than have room for their first slots
copies for the rest. Without zero copy there is no such limit, so a file system
whose requests wait for each other in such numbers must not take transfers.

**What it may cost.** The kernel allocates a list of the pages for each such
request, and takes them back at the reply. For 4 KiB that can be more than the
copy. Nobody has measured how fast zero copy is (2026-12-29): that takes a real
computer with Linux 7.3, which russ does not have, and a guest without KVM
cannot tell. The benchmark then has to say from which size on it pays.

### Passthrough

From Linux 6.9 on a file can be opened so that the kernel itself reads and
writes a backing file, and the server gets no READ or WRITE for it. On a virtual
machine with 4 CPUs, Linux 6.18 and ext4, a program reads 4 KiB from the example
in 0.4 us instead of 7.5, and writes 1 MiB in 86 us instead of 258
(`//bench:loopback_bench`, one thread, 2026-12-29). But the server cannot even
see that they happen. It takes `CAP_SYS_ADMIN`, and a backing file whose file
system is not itself stacked on another (`fs/fuse/backing.c`, Linux v7.3).
`fusewire::BackingFile` tells the kernel of a file, and a file system names it
in the reply to an open.

The kernel wants all opens of a node that last at the same time to name one
backing file, or none. So the example tells the kernel of a file when it is
first opened, and keeps that for as long as the node: each open then has the
same answer. A file that the kernel does not take is served as before.

**A limitation.** A write by an ordinary user takes setuid and setgid away from
a file. With passthrough FUSE does that before it writes, for the user that
writes, but by the mode that it has seen last. The file system of the backing
file looks at the true mode, but for the server, which is root and may keep the
bits. So they stay if someone sets them in the source itself, not through the
mount, while a user has the file open for writing, and nobody opens the file or
asks for its attributes through the mount between that and the user's write.
That takes someone who changes the source beside the mount, and a user who may
write a file that is just being made setuid. A server without passthrough takes
the bits away itself. The example does not work around it (russ, 2026-12-29:
"Document that limitation and don't work around it. Let's plan a kernel patch
eventually").

**Stores that come after the release.** A mapping of such a file is one of the
backing file, and does not keep the FUSE file open. So a program that maps a
file shared and writable, and closes it, makes the kernel send the last RELEASE,
and can still store through the mapping. The stores change the backing file's
data, blocks, mtime and ctime, and the server gets no request for them, nor for
the `munmap`. The mapping does keep the node: its last forget comes after the
last store. A server that has recorded a file's attributes, or has let the
kernel cache them, can only trust them again then. dircachefs found this, and
its design describes it under "mmap after close". `MayChangeUnseen` of the
server says which nodes that may be: each that was opened for writing with a
backing file, from the reply to that open until its last forget. That is more
than those with a mapping, since the kernel tells of none.

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The threads that serve a connection, 8 for each CPU, each with a ring.
#ifndef FUSEWIRE_RING_SERVER_H_
#define FUSEWIRE_RING_SERVER_H_

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/thread.h"
#include "fusewire/device_messages.h"
#include "fusewire/init_answer.h"
#include "fusewire/own_file.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"

namespace fusewire {

// How many slots the kernel has for the requests of one CPU from the start. A
// thread adds one whenever all of them serve a request, so that a request never
// waits for others that wait for it, such as the unlock that they need.
//
// They are not all added so, because a request that comes before the new slot
// gets there only by another one that the thread asks the kernel for
// (TakeWaitingRequest, OwnRequests). Neither works for a CPU that the cpuset of
// this process leaves out, or at a limit on threads, which is logged: there it
// waits until another is answered.
// chosen: well above the few that wait for a disk at once. With buffers of 1
// MiB, 31 slots that were never used took about 120 KiB for each CPU, a quarter
// of it page tables (Linux 6.18.68, 2026-12-27). A slot keeps the memory that
// its largest request or reply has used.
inline constexpr size_t kSlotsOfQueue = 32;

// clang needs it for the `!mutex_` of an annotation.
using co::operator!;

// Serves a connection from its AnswerInit to its end:
//
//   RingServer threads(device, mount, payload, server, pool, on_failure);
//   absl::Status started = threads.Start(plan);
//   ... if that failed, ends the connection ...
//
class RingServer {
 public:
  // `mount` is OwnRequests', and `payload` is AnswerInit's. `server`
  // answers the requests, on all the threads at once: a coroutine stays on the
  // thread it started on, and must not block it. `pool` carries out what a ring
  // cannot. All of them outlive this.
  //
  // `on_failure` gets what stopped a queue, a thread's reading of the device,
  // a reply there, or the server's Work, after a good Start, while the
  // connection had not ended. Programs would wait for ever, so it ends the
  // connection. It is called on any of the threads, perhaps on several at once,
  // or while the connection is already ending: a reply may then get ENOENT.
  RingServer(const bedrock::FileDescriptor &device, dev_t mount,
             PayloadSize payload, RequestServer &server,
             bedrock::BlockingPool &pool,
             absl::FunctionRef<void(const absl::Status &)> on_failure
             [[clang::lifetimebound]]);
  RingServer(const RingServer &) = delete;
  RingServer &operator=(const RingServer &) = delete;
  RingServer(RingServer &&) = delete;
  RingServer &operator=(RingServer &&) = delete;
  // Waits for the threads, which end with the connection and not before: only
  // the kernel can end the command of a slot. So the connection has ended, or
  // is about to, also after a Start that failed. The coroutines that still
  // answer requests are then cancelled.
  ~RingServer();

  // Starts the threads of `plan`, once, and returns when the kernel has a slot
  // for each queue: it then sends requests. Otherwise the first failure. The
  // threads have the caller's signal mask.
  absl::Status Start(std::span<const RingThread> plan)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  // Starts to make the threads' OwnFile through `copy`, after a good Start, and
  // does not wait (OwnFile::Start). Once it is there, each thread looks for
  // requests that wait. Without it they ask by OwnRequests alone.
  absl::Status MakeOwnFile(bedrock::FileDescriptor copy)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  // Readable once a thread has ended after a good Start: the connection has
  // ended, or on_failure ends it. Nothing else makes it readable, so a thread
  // that waits for it sleeps while requests are served. One that waits for
  // the device instead is woken by each message (fs/fuse/dev.c:fuse_dev_poll,
  // Linux v6.18).
  const bedrock::FileDescriptor &ended() const { return ended_; }

  // Cancels the coroutine that answers the request `unique`, on whichever
  // thread it is, and does nothing when none does. Only that thread is woken.
  // The kernel's own interrupts come here. From any thread, and it does not
  // wait for the coroutine.
  // Not in line, because work.txt names it.
  ABSL_ATTRIBUTE_NOINLINE void Interrupt(uint64_t unique)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

 private:
  // One of the kernel's queues, which the threads that serve it share.
  class Queue;
  // What one thread serves with.
  class Lane;
  // Which thread one is.
  struct Place {
    // Its number in messages_.
    size_t number = 0;
    // The one it stays on.
    int cpu = 0;
    // How many threads serve `queues`.
    size_t threads = 1;
    // Its number among those.
    size_t of_queue = 0;
    std::vector<Queue *absl_nonnull> queues = {};
  };

  // Makes what `threads` threads use.
  absl::Status Open(size_t threads);
  absl::Status StartThread(const Place &place)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Starts the threads of each of `places` but the first, which runs. Nobody
  // misses one that can't start, and the log says so. Waits until the others
  // have.
  void StartOthers(std::span<Place> places)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Waits until each thread has started or failed to: the first failure.
  absl::Status WaitForStart() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Has a thread begin the server's Work, after StartOthers. `first` is the
  // number of the first of those, in messages_.
  void BeginWork(size_t first) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // What a thread does. Says once, by Started, how its start went.
  void Run(const Place &place) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  void Started(const absl::Status &status)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Has each thread look for requests that wait, now that OwnFile is there.
  // On the thread of OwnFile.
  void OwnFileIsThere() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Cancels every request that is served, on all the threads.
  void CancelAll() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Runs `lane` until its coroutines have ended, or until its ring fails, which
  // it returns. Calls on_failure_ with the first failure of its slots, unless
  // one was `reported`, and with that of its reader.
  absl::Status RunToEnd(Lane &lane, bool reported)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  const bedrock::FileDescriptor &device_;
  const dev_t mount_;
  const PayloadSize payload_;
  // Each of the threads reads them.
  DeviceMessages messages_;
  RequestServer &server_;
  bedrock::BlockingPool &pool_;
  const absl::FunctionRef<void(const absl::Status &)> on_failure_;
  bedrock::FileDescriptor ended_;
  absl::Mutex mutex_;
  // How many threads have not called Started.
  int starting_ ABSL_GUARDED_BY(mutex_) = 0;
  // The first failure of a start.
  absl::Status started_ ABSL_GUARDED_BY(mutex_);
  // Of the threads that serve.
  std::vector<Lane *> lanes_ ABSL_GUARDED_BY(mutex_);
  // Its thread uses mutex_ and lanes_, so it is after them. No join of the two
  // members below can hang: a thread of threads_ ends with the connection, and
  // that of own_file_ waits for requests that the end fails. It takes mutex_,
  // which nobody who joins it holds.
  OwnFile own_file_;
  // Set by Start, before the threads that use them.
  std::vector<absl_nonnull std::unique_ptr<Queue>> queues_;
  // Last: they use the members above until they are joined.
  std::vector<bedrock::Thread> threads_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_RING_SERVER_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/ring_server.h"

#include <linux/fuse.h>
#include <sched.h>
#include <sys/types.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/debugging/leak_check.h"
#include "absl/functional/function_ref.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/thread.h"
#include "fusewire/cpu_share.h"
#include "fusewire/device_messages.h"
#include "fusewire/init_answer.h"
#include "fusewire/own_file.h"
#include "fusewire/own_requests.h"
#include "fusewire/payload_pool.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"
#include "fusewire/shared_list.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/pool.h"
#include "ringwork/ring.h"
#include "ringwork/status_macros.h"

namespace fusewire {
namespace {

// chosen: more operations than a thread has in flight at most times. Others
// wait their turn (co::Ring::Create).
constexpr unsigned kRingEntries = 256;

// The number, in its CpuShare, of the thread that has a queue's first slots.
// The others make no call that blocks yet, so the pool makes each
// (CpuShare::MayCall).
constexpr size_t kFirstThread = 0;

// Has `own` and `file` answer their requests of one queue, and `others` serve
// the rest. All three outlive this.
class OwnFirst final : public SlotServer {
 public:
  OwnFirst(OwnRequests &own, OwnFile &file, AfterForgets &others)
      : own_(own), file_(file), others_(others) {}
  OwnFirst(const OwnFirst &) = delete;
  OwnFirst &operator=(const OwnFirst &) = delete;
  OwnFirst(OwnFirst &&) = delete;
  OwnFirst &operator=(OwnFirst &&) = delete;
  ~OwnFirst() override = default;

  // No coroutine, so that a request costs no other than the server's.
  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> Serve(
      RingSlot &slot) override {
    if (own_.IsOurs(slot.header())) return OwnRequests::Answer(slot);
    if (file_.IsOurs(slot.header(), slot.payload())) return file_.Answer(slot);
    return others_.Serve(slot);
  }

 private:
  OwnRequests &own_;
  OwnFile &file_;
  AfterForgets &others_;
};

// The coroutine of the server's own work.
struct Work {
  Work(co::Io &io, RequestServer &server) : request(io, server.Work()) {}

  co::Request<absl::Status> request;
};

// Whether `ended`, a slot's or the reader's, is the connection's end, and not
// something else that went wrong.
bool IsEnd(const absl::Status &ended) {
  int error = bedrock::StatusToErrno(ended);
  return error == ENOTCONN || error == ECONNABORTED || error == ENODEV;
}

// How the slots of a thread ended that have.
class SlotEnds {
 public:
  // One has ended with `status`.
  void Add(const absl::Status &status) {
    first_.Update(status);
    if (IsEnd(status)) {
      met_the_end_ = true;
    } else {
      failure_.Update(status);
    }
  }

  // The first one's status. OK while none has ended.
  const absl::Status &first() const { return first_; }
  // The first one's that was not the connection's end. OK while there is none.
  const absl::Status &failure() const { return failure_; }
  // Whether one met the connection's end.
  bool met_the_end() const { return met_the_end_; }

 private:
  absl::Status first_;
  absl::Status failure_;
  bool met_the_end_ = false;
};

// What a thread has of a queue, and has not given to the queue's CpuShare. What
// the constructor takes is the thread's, and outlives this.
struct OfThread {
  OfThread(co::Io &ring, SlotEnds &slot_ends, OwnRequests &own, OwnFile &file,
           AfterForgets &others)
      : io(ring), ends(slot_ends), server(own, file, others) {}

  co::Io &io;
  SlotEnds &ends;
  OwnFirst server;
  // The slots whose request has not started.
  SharedList arrived;
  // Those whose reply is made and not sent.
  SharedList answered;
  // How many the kernel has: empty, or with a request on its way to `arrived`.
  size_t fetching = 0;
  // How many have a request that has started and is not answered.
  size_t started = 0;
};

// A slot of a queue. While the kernel has it, and while its request is served,
// it is the slot of one thread. In between any thread may take it
// (fs/fuse/dev_uring.c:fuse_uring_commit_fetch, Linux v6.18).
class Served final : public SharedSlot {
 public:
  // With RingSlot's arguments.
  Served(const bedrock::FileDescriptor &device, uint16_t queue,
         size_t payload_size)
      : slot_(device, queue, payload_size, arrivals_) {}
  Served(const bedrock::FileDescriptor &device, uint16_t queue,
         PayloadPool &pool, uint16_t place)
      : slot_(device, queue, pool, place, arrivals_) {}

  // Has the thread of `by` answer the request that has come. This is in no
  // list. `by` outlives the request.
  void Start(OfThread &by) {
    of_.store(&by, std::memory_order_relaxed);
    ++by.started;
    slot_.Start(by.io, by.server);
  }
  // After Start, on its thread: if the server has answered, lists this among
  // the replies, and returns true. Fetch is next.
  bool Answer() {
    if (!slot_.TakeReply()) return false;
    OfThread &of = *of_.load(std::memory_order_relaxed);
    of_.store(nullptr, std::memory_order_relaxed);
    --of.started;
    of.answered.Add(*this);
    return true;
  }
  // Sends the reply, if there is one, and asks for the next request, for the
  // thread of `by`, which outlives it. This is in no list.
  void Fetch(OfThread &by) {
    of_.store(&by, std::memory_order_relaxed);
    ++by.fetching;
    slot_.Fetch(by.io);
  }

  // Whether a request of it is on its way to the thread of `mine`, or there, or
  // served there. From any thread.
  bool IsOf(const OfThread &mine) const {
    return of_.load(std::memory_order_relaxed) == &mine;
  }

  RingSlot &slot() { return slot_; }

  // The request that is to be interrupted, whoever has it by then. Under the
  // queue's lock.
  std::optional<uint64_t> interrupted;

 private:
  // Gets what comes to slot_.
  class Arrivals final : public SlotOwner {
   public:
    explicit Arrivals(Served &served) : served_(served) {}

    void Fetched(RingSlot & /*slot*/, const absl::Status &status) override {
      OfThread &of = *served_.of_.load(std::memory_order_relaxed);
      --of.fetching;
      if (status.ok()) {
        of.arrived.Add(served_);
      } else {
        served_.of_.store(nullptr, std::memory_order_relaxed);
        of.ends.Add(status);
      }
    }

   private:
    Served &served_;
  };

  // Whose it is, and who alone writes this. Null while it is nobody's: its
  // reply is made, or it has ended.
  std::atomic<OfThread *absl_nullable> of_ = nullptr;
  Arrivals arrivals_{*this};
  RingSlot slot_;
};

// Takes the oldest slot of `slots`, if there is one.
Served *absl_nullable TakeFrom(SharedList &slots) {
  return static_cast<Served *>(slots.Take());
}

// Makes the kernel's queue `queue` one for zero copy, with a pool that is then
// in `pool`. If it fails without one, the queue is as before.
co::Co<absl::Status> MakePool(std::optional<PayloadPool> &pool,
                              const bedrock::FileDescriptor &device,
                              uint16_t queue, size_t payload_size) {
  absl::StatusOr<PayloadPool> reserved =
      PayloadPool::ForPayloadsOf(payload_size);
  if (!reserved.ok()) co_return reserved.status();
  CO_RETURN_IF_ERROR(co_await PayloadPool::MakeQueue(device, queue));
  pool.emplace(*std::move(reserved));
  co_return co_await pool->GiveTo(device, queue);
}

// That coroutine.
struct PoolMaking {
  PoolMaking(co::Io &io, std::optional<PayloadPool> &pool,
             const bedrock::FileDescriptor &device, uint16_t queue,
             size_t payload_size)
      : request(io, MakePool(pool, device, queue, payload_size)) {}

  co::Request<absl::Status> request;
};

// Tells `on_failure` of `failure`, if it is one and none was `reported`.
void ReportOnce(absl::FunctionRef<void(const absl::Status &)> on_failure,
                const absl::Status &failure, bool &reported) {
  if (!failure.ok() && !std::exchange(reported, true)) on_failure(failure);
}

}  // namespace

// One of the kernel's queues, and its slots, for the threads that serve it.
class RingServer::Queue {
 public:
  Queue(uint16_t queue, size_t threads) : number(queue), share(threads) {}

  // Notes that the request `unique` is to be interrupted. Whether the thread of
  // `mine` has it. From any thread.
  bool Interrupt(uint64_t unique, const OfThread &mine)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex) {
    absl::MutexLock lock(mutex);
    bool is_mine = false;
    for (const std::unique_ptr<Served> &slot : slots) {
      if (!slot->slot().Has(unique)) continue;
      slot->interrupted = unique;
      is_mine |= slot->IsOf(mine);
    }
    return is_mine;
  }

  // The slots of the thread of `mine`, which calls this.
  std::vector<Served *> Of(const OfThread &mine)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex) {
    absl::MutexLock lock(mutex);
    std::vector<Served *> found;
    for (const std::unique_ptr<Served> &slot : slots) {
      if (slot->IsOf(mine)) found.push_back(slot.get());
    }
    return found;
  }

  // What is to be interrupted of `slot`, once.
  std::optional<uint64_t> TakeInterrupted(Served &slot)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex) {
    absl::MutexLock lock(mutex);
    return std::exchange(slot.interrupted, std::nullopt);
  }

  const uint16_t number;
  // How many threads use it. One whose ring has failed never stops: the kernel
  // may still write to the slots, so they stay.
  std::atomic<size_t> users = 0;
  absl::Mutex mutex;
  CpuShare share ABSL_GUARDED_BY(mutex);
  // If it is for zero copy. Of its only thread. Before the slots, which use it.
  std::optional<PayloadPool> pool;
  // Each stays where it is.
  std::vector<std::unique_ptr<Served>> slots ABSL_GUARDED_BY(mutex);
};

class RingServer::Lane {
 public:
  // `thread` is the number of its thread in `messages`, which stays on `cpu`,
  // and `mount` is OwnRequests'.
  Lane(RequestServer &server, DeviceMessages &messages, size_t thread, int cpu,
       dev_t mount, OwnFile &file)
      : file_(file),
        messages_(messages),
        thread_(thread),
        cpu_(cpu),
        in_order_(server, messages, thread),
        requests_(mount) {}

  Lane(const Lane &) = delete;
  Lane &operator=(const Lane &) = delete;
  Lane(Lane &&) = delete;
  Lane &operator=(Lane &&) = delete;
  // Not when the ring has failed: then the kernel keeps this and the queues.
  ~Lane() {
    for (Part &part : parts_) --part.queue.users;
  }

  // Makes the ring.
  absl::Status Open(bedrock::BlockingPool &pool) {
    ASSIGN_OR_RETURN(wake_, bedrock::syscalls::eventfd(0));
    blocking_.emplace(pool, inbox_);
    ASSIGN_OR_RETURN(ring_,
                     co::Ring::Create(kRingEntries, *blocking_, wake_,
                                      [this] { inbox_.FinishAnswered(); }));
    return absl::OkStatus();
  }

  // Has this serve `queue`, as the thread `number` of it. After Open, and
  // before AddFirstSlots.
  void Add(Queue &queue, size_t number) {
    ++queue.users;
    parts_.emplace_back(queue, number, *ring_, ends_, requests_, file_,
                        in_order_);
  }

  // Readies its queues for zero copy, as many as the kernel lets and the ring
  // has places for. The others copy, with memory of their own for each slot.
  // Fails if the ring does, or if the kernel has made a queue that can't copy
  // and then refused its pool. The kernel may still write to this then.
  absl::Status MakePools(const bedrock::FileDescriptor &device,
                         size_t payload_size) {
    absl::Status made = ring_->MakeBufferTable(co::Ring::kMostBuffers);
    size_t places = co::Ring::kMostBuffers;
    for (Part &part : parts_) {
      if (!made.ok() || places < kSlotsOfQueue) break;
      places -= kSlotsOfQueue;
      Queue &queue = part.queue;
      making_.emplace(*ring_, queue.pool, device, queue.number, payload_size);
      making_->request.Start();
      while (!making_->request.result().has_value()) {
        RETURN_IF_ERROR(ring_->RunOnce());
      }
      made = making_->request.result().value_or(absl::OkStatus());
      if (!made.ok() && queue.pool.has_value()) return made;
    }
    // Most often the kernel is older than 7.3, or this lacks CAP_SYS_ADMIN.
    // Once, as each thread meets the same.
    if (!made.ok()) {
      LOG_FIRST_N(INFO, 1) << "Reads and writes are copied: " << made;
    }
    return absl::OkStatus();
  }

  // Hands the kernel the first slots of each queue, with the next RunOnce.
  void AddFirstSlots(const bedrock::FileDescriptor &device,
                     size_t payload_size) {
    for (Part &part : parts_) {
      for (size_t i = 0; i < kSlotsOfQueue; ++i) {
        AddSlot(part, device, payload_size);
      }
    }
  }

  // Gives each queue whose slots all serve a request one more. After RunOnce.
  void AddFreeSlots(const bedrock::FileDescriptor &device,
                    size_t payload_size) {
    // A slot that has ended has met the connection's end, or brings it.
    if (cancel_all_ || !ends_.first().ok()) return;
    LookForNewFile();
    if (!look_) return;
    look_ = false;
    for (Part &part : parts_) {
      if (NeedsSlot(part)) {
        if (!HasRoom(part.queue)) {
          LOG_FIRST_N(WARNING, 1)
              << "Each slot of a queue serves a request, and it can't have "
                 "more. Others wait until one is answered.";
          continue;
        }
        AddSlot(part, device, payload_size);
        part.take = true;
        look_ = true;
        // The next RunOnce hands it over and returns.
        Wake();
      } else if (std::exchange(part.take, false)) {
        TakeWaiting(part.queue, device);
      }
    }
  }

  // Has the thread take the requests that wait, for the own file is there now.
  // From any thread, once.
  void FileIsThere() {
    file_is_new_ = true;
    Wake();
  }

  // Starts the coroutine of each request that has come, the oldest of a queue
  // first. Sends the replies to those that end at once, and AnswerEnded's. Not
  // from a coroutine.
  void StartArrived() {
    for (Part &part : parts_) {
      if (!part.mine.arrived.empty() || !part.mine.answered.empty()) {
        TakeTurn(part);
      }
    }
  }

  // Makes the replies to the requests whose server has answered since, which
  // StartArrived sends. After RunOnce, where alone a coroutine that waits goes
  // on, and before HandleInterrupts. Not from a coroutine.
  void AnswerEnded() {
    SharedList waited = std::exchange(waiting_, {});
    while (Served *slot = TakeFrom(waited)) {
      if (!slot->Answer()) waiting_.Add(*slot);
    }
  }

  // Starts to read what the device says beside the ring.
  void ReadDevice(const bedrock::FileDescriptor &device) {
    reader_.emplace(device, messages_, thread_);
  }
  // Goes on with that, if it has started. After RunOnce and before
  // HandleInterrupts, and not from a coroutine. The kernel interrupts a request
  // only once it has sent it, which it does while this thread is in the ring
  // (fs/fuse/dev_uring.c:fuse_uring_send, Linux v6.18), and RunOnce has handled
  // all that was sent. So nothing between the two enters the ring, unless it
  // handles the completions of the slots itself.
  void ContinueToRead() {
    if (reader_.has_value()) reader_->Continue(*ring_);
  }

  size_t thread() const { return thread_; }
  // Has the thread start the server's own work. From any thread, once.
  void AskForWork() {
    work_asked_ = true;
    Wake();
  }
  // Starts it, that of `server`, if somebody has asked and the connection has
  // not ended.
  void StartWorkIfAsked(RequestServer &server) {
    if (!work_asked_ || work_.has_value() || cancel_all_) return;
    work_.emplace(*ring_, server);
    work_->request.Start();
  }

  // Has the next RunOnce return, whatever else happens.
  void Wake() {
    bedrock::LogIfFailed(bedrock::syscalls::eventfd_write(wake_, 1),
                         "a wake of a ring's thread");
  }
  absl::Status RunOnce() { return ring_->RunOnce(); }
  // Binds the thread again if it runs elsewhere than on its CPU: the kernel
  // moves it when that one goes offline, and leaves it there when it is back.
  // So it also undoes what taskset(1) does to it.
  void ReturnToCpu() const {
    if (sched_getcpu() == cpu_) return;
    // EINVAL while the CPU is offline: it is tried again after the next wake.
    if (bedrock::syscalls::sched_setaffinity(0, OnlyCpu(cpu_)).ok()) {
      LOG(INFO) << "A ring's thread is back on CPU " << cpu_;
    }
  }

  // Has the thread interrupt the request `unique` if it has it. From any
  // thread.
  void Interrupt(uint64_t unique) {
    bool is_mine = false;
    for (Part &part : parts_) {
      if (part.queue.Interrupt(unique, part.mine)) is_mine = true;
    }
    if (!is_mine) return;
    has_interrupts_ = true;
    Wake();
  }
  // Has the thread cancel each request that it serves, and each that it still
  // gets, for the connection has ended. From any thread.
  void CancelAll() {
    cancel_all_ = true;
    Wake();
  }
  // Does what those two asked for. After RunOnce and not within it: the kernel
  // lets a request be interrupted a moment before this thread has its
  // completion, and RunOnce returns with none left.
  void HandleInterrupts() {
    // Mostly so. One that this misses has a Wake to come.
    if (!has_interrupts_ && !cancel_all_) return;
    has_interrupts_ = false;
    for (Part &part : parts_) {
      for (Served *served : part.queue.Of(part.mine)) {
        RingSlot &slot = served->slot();
        std::optional<uint64_t> unique = part.queue.TakeInterrupted(*served);
        if (cancel_all_) unique = slot.header().unique;
        if (unique.has_value()) slot.Interrupt(*unique);
      }
    }
    if (cancel_all_ && work_.has_value()) work_->request.Cancel();
  }

  // How the slots ended that have.
  const SlotEnds &ends() const { return ends_; }
  // What stopped the reader of the device, if that was not the connection's
  // end.
  absl::Status ReaderFailed() const {
    return IsEnd(ReaderEnded()) ? absl::OkStatus() : ReaderEnded();
  }
  // What the server's own work failed with, if it was not cancelled.
  absl::Status WorkFailed() {
    if (!work_.has_value()) return absl::OkStatus();
    absl::Status ended = work_->request.result().value_or(absl::OkStatus());
    if (bedrock::StatusToErrno(ended) == ECANCELED && cancel_all_) {
      return absl::OkStatus();
    }
    return ended;
  }
  // Whether a slot or the reader has met the connection's end.
  bool MetTheEnd() const { return ends_.met_the_end() || IsEnd(ReaderEnded()); }
  // Whether the thread is done: nothing of it is in flight any more. One with
  // no slot is not, until it learns of the connection's end or can't read of
  // it. After StartArrived, which leaves no reply with the thread. One that it
  // leaves on the queue's list is for a thread that runs, and that one is not
  // done before it has sent it (CpuShare::Stop).
  bool AllEnded() {
    if (!cancel_all_ && ends_.first().ok() && ReaderEnded().ok()) return false;
    if (reader_.has_value() && reader_->in_flight()) return false;
    if (work_.has_value() && !work_->request.result().has_value()) return false;
    if (absl::c_any_of(parts_, [](const Part &part) {
          return part.mine.fetching != 0 || part.mine.started != 0;
        })) {
      return false;
    }
    bool stopped = true;
    for (Part &part : parts_) {
      absl::MutexLock lock(part.queue.mutex);
      stopped &= part.queue.share.Stop(part.number);
    }
    return stopped;
  }

 private:
  // A queue, and what this thread has of it.
  struct Part {
    // OfThread's.
    Part(Queue &of, size_t thread, co::Io &io, SlotEnds &ends, OwnRequests &own,
         OwnFile &file, AfterForgets &others)
        : queue(of), number(thread), mine(io, ends, own, file, others) {}

    Queue &queue;
    // The thread's in the queue's CpuShare.
    const size_t number;
    OfThread mine;
    // Whether TakeWaiting has to follow, once a slot is free: it has a slot
    // more, or the own file is new.
    bool take = false;
  };

  // Starts all that has come to the queue of `part`, and sends the replies. It
  // lets go of the lock around each coroutine, and sends without it.
  void TakeTurn(Part &part) {
    Queue &queue = part.queue;
    OfThread &mine = part.mine;
    queue.mutex.lock();
    // Nobody has left it the reading of the device: no thread makes a call.
    queue.share.Run(part.number);
    while (SharedSlot *claimed =
               queue.share.Claim(part.number, mine.arrived, mine.answered)) {
      queue.mutex.unlock();
      auto &slot = static_cast<Served &>(*claimed);
      slot.Start(mine);
      if (!slot.Answer()) waiting_.Add(slot);
      queue.mutex.lock();
    }
    // Still under the lock of the Claim that found none, which has put the
    // replies on the list: this takes them back, and never asks to claim again.
    // As no other thread runs, `send` is true.
    queue.share.End(part.number, mine.answered, mine.started, mine.fetching);
    queue.mutex.unlock();
    while (Served *slot = TakeFrom(mine.answered)) slot->Fetch(mine);
    if (mine.fetching == 0) look_ = true;
  }

  // Whether each slot of the queue of `part` serves a request.
  static bool NeedsSlot(Part &part) {
    OfThread &mine = part.mine;
    absl::MutexLock lock(part.queue.mutex);
    // Not kHeld: only a thread that makes a call itself holds a no-op.
    return part.queue.share.NeedsSlot(part.number, mine.fetching + mine.started,
                                      mine.started,
                                      mine.answered) == CpuShare::More::kNew;
  }

  // Whether `queue` may have a slot more. One without a pool always may.
  bool HasRoom(Queue &queue) const {
    absl::MutexLock lock(queue.mutex);
    return !queue.pool.has_value() ||
           (queue.slots.size() < queue.pool->buffers() &&
            places_ < co::Ring::kMostBuffers);
  }

  // The queue of `part` HasRoom.
  void AddSlot(Part &part, const bedrock::FileDescriptor &device,
               size_t payload_size) {
    Queue &queue = part.queue;
    auto slot =
        queue.pool.has_value()
            ? std::make_unique<Served>(device, queue.number, *queue.pool,
                                       places_++)
            : std::make_unique<Served>(device, queue.number, payload_size);
    slot->Fetch(part.mine);
    absl::MutexLock lock(queue.mutex);
    queue.slots.push_back(std::move(slot));
    queue.share.SetOpen(part.number, part.mine.fetching);
  }

  // The number of a no-op. The kernel finds the slot of a reply by it, so no
  // two threads of a queue have the same
  // (fs/fuse/dev_uring.c:fuse_uring_commit_fetch, Linux v6.18).
  uint64_t NextNoOp() {
    return (noops_++ * CpuShare::kMostThreads) + parts_.front().number;
  }

  // Has a free slot of `queue` take a request that found none.
  void TakeWaiting(const Queue &queue, const bedrock::FileDescriptor &device) {
    // The cheap way needs a regular file, and the kernel puts what it asks for
    // on the queue of this CPU.
    if (sched_getcpu() == queue.number && file_.known() &&
        TakeWaitingRequest(device, OwnFile::kNode, NextNoOp()).ok()) {
      return;
    }
    bedrock::LogIfFailed(requests_.Ask(queue.number),
                         "a slot for a request that waits");
  }

  // Once the own file is new: a request may have waited from before, when it
  // could not be asked for.
  void LookForNewFile() {
    if (!file_is_new_.load()) return;
    file_is_new_ = false;
    for (Part &part : parts_) part.take = true;
    look_ = true;
  }

  // How the reader of the device ended. OK while it has not.
  absl::Status ReaderEnded() const {
    return reader_.has_value() ? reader_->ended() : absl::OkStatus();
  }

  OwnFile &file_;
  DeviceMessages &messages_;
  const size_t thread_;
  const int cpu_;
  AfterForgets in_order_;
  // The queues are this thread's, so what it asks for comes to it.
  OwnRequests requests_;
  bedrock::FileDescriptor wake_;
  // What other threads answered.
  co::Inbox inbox_{[this] { Wake(); }};
  // Set by Open.
  std::optional<co::PoolIo> blocking_;
  absl_nullable std::unique_ptr<co::Ring> ring_;
  SlotEnds ends_;
  // Those whose coroutine has started and not ended, or has ended within the
  // RunOnce that runs.
  SharedList waiting_;
  // Whether AddFreeSlots has to look at the queues: one had no free slot after
  // a turn, or a slot was added.
  bool look_ = false;
  // Each stays where it is, for its slots know it.
  std::deque<Part> parts_;
  // The last one.
  std::optional<PoolMaking> making_;
  // How many places of the ring's table of buffers the slots have.
  uint16_t places_ = 0;
  // How many no-ops it has asked for.
  uint64_t noops_ = 0;
  std::optional<DeviceReader> reader_;
  std::atomic<bool> work_asked_ = false;
  std::atomic<bool> file_is_new_ = false;
  std::optional<Work> work_;
  // Whether a slot of the thread has one (Served::interrupted).
  std::atomic<bool> has_interrupts_ = false;
  // Stays set: a slot may still get a request after this. The kernel wakes the
  // reader of the device before it stops the ring's queues
  // (fs/fuse/dev.c:fuse_abort_conn, Linux v6.18).
  std::atomic<bool> cancel_all_ = false;
};

RingServer::RingServer(const bedrock::FileDescriptor &device, dev_t mount,
                       PayloadSize payload, RequestServer &server,
                       bedrock::BlockingPool &pool,
                       absl::FunctionRef<void(const absl::Status &)> on_failure)
    : device_(device),
      mount_(mount),
      payload_(payload),
      messages_(
          device, payload.bytes, server,
          [this](uint64_t unique) { Interrupt(unique); }, on_failure),
      server_(server),
      pool_(pool),
      on_failure_(on_failure) {}

RingServer::~RingServer() {
  threads_.clear();
  for (std::unique_ptr<Queue> &queue : queues_) {
    if (queue->users != 0) absl::IgnoreLeak(queue.release());
  }
}

absl::Status RingServer::Open(size_t threads) {
  ASSIGN_OR_RETURN(ended_, bedrock::syscalls::eventfd(0));
  return messages_.Open(threads);
}

absl::Status RingServer::Start(std::span<const RingThread> plan) {
  size_t threads = 0;
  for (const RingThread &planned : plan) threads += planned.threads;
  RETURN_IF_ERROR(Open(threads));
  std::vector<Place> places;
  for (const RingThread &planned : plan) {
    places.push_back({.number = places.size(),
                      .cpu = planned.cpu,
                      .threads = planned.threads});
    for (uint16_t queue : planned.queues) {
      queues_.push_back(std::make_unique<Queue>(queue, planned.threads));
      places.back().queues.push_back(queues_.back().get());
    }
    // WaitForStart gives what it fails with.
    if (!StartThread(places.back()).ok()) break;
  }
  RETURN_IF_ERROR(WaitForStart());
  StartOthers(places);
  return absl::OkStatus();
}

void RingServer::StartOthers(std::span<Place> places) {
  size_t number = places.size();
  for (Place &place : places) {
    for (place.of_queue = 1; place.of_queue < place.threads; ++place.of_queue) {
      place.number = number++;
      bedrock::LogIfFailed(StartThread(place), "one more thread of a CPU");
    }
  }
}

absl::Status RingServer::MakeOwnFile(bedrock::FileDescriptor copy) {
  return own_file_.Start(std::move(copy), [this] { OwnFileIsThere(); });
}

void RingServer::OwnFileIsThere() {
  absl::MutexLock lock(mutex_);
  for (Lane *lane : lanes_) lane->FileIsThere();
}

absl::Status RingServer::StartThread(const Place &place) {
  {
    absl::MutexLock lock(mutex_);
    ++starting_;
  }
  bedrock::Thread::Options options = {.name = absl::StrCat("fuse-", place.cpu),
                                      .affinity = OnlyCpu(place.cpu)};
  absl::StatusOr<bedrock::Thread> started =
      bedrock::Thread::Start(std::move(options), [this, place] { Run(place); });
  if (!started.ok()) {
    Started(started.status());
    return started.status();
  }
  threads_.push_back(*std::move(started));
  return absl::OkStatus();
}

absl::Status RingServer::WaitForStart() {
  absl::MutexLock lock(mutex_);
  auto all = [this]()
                 ABSL_SHARED_LOCKS_REQUIRED(mutex_) { return starting_ == 0; };
  mutex_.Await(absl::Condition(&all));
  // Not before: a failure of it would make the start fail, for another reason.
  if (started_.ok()) {
    for (Lane *lane : lanes_) {
      if (lane->thread() == 0) lane->AskForWork();
    }
  }
  return started_;
}

void RingServer::Started(const absl::Status &status) {
  absl::MutexLock lock(mutex_);
  started_.Update(status);
  --starting_;
}

void RingServer::Interrupt(uint64_t unique) {
  absl::MutexLock lock(mutex_);
  for (Lane *lane : lanes_) lane->Interrupt(unique);
}

void RingServer::CancelAll() {
  absl::MutexLock lock(mutex_);
  for (Lane *lane : lanes_) lane->CancelAll();
}

void RingServer::Run(const Place &place) {
  auto lane = std::make_unique<Lane>(server_, messages_, place.number,
                                     place.cpu, mount_, own_file_);
  if (absl::Status opened = lane->Open(pool_); !opened.ok()) {
    Started(opened);
    return;
  }
  for (Queue *absl_nonnull queue : place.queues) {
    lane->Add(*queue, place.of_queue);
  }
  // The others get slots only as they send replies.
  bool has_first_slots = place.of_queue == kFirstThread;
  if (server_.zero_copy() && !payload_.exact) {
    // The kernel would cut a pool into buffers of another size.
    LOG_FIRST_N(INFO, 1) << "Reads and writes are copied: the largest write is "
                            "smaller than the pages of a request";
  } else if (server_.zero_copy()) {
    if (absl::Status made = lane->MakePools(device_, payload_.bytes);
        !made.ok()) {
      Started(made);
      absl::IgnoreLeak(lane.release());
      return;
    }
  }
  if (has_first_slots) lane->AddFirstSlots(device_, payload_.bytes);
  // Before the kernel has the slots, so before it has a request to interrupt.
  {
    absl::MutexLock lock(mutex_);
    lanes_.push_back(lane.get());
  }
  // The kernel answers a registration that it refuses at once, and any other
  // only with a request. So this has the first RunOnce return when it has
  // handed all of them over.
  lane->Wake();
  absl::Status ran = lane->RunOnce();
  absl::Status started = ran.ok() ? lane->ends().first() : ran;
  Started(started);

  // Its end is no failure of the start, which is about the queues.
  if (started.ok()) lane->ReadDevice(device_);
  if (ran.ok()) ran = RunToEnd(*lane, !started.ok());
  {
    absl::MutexLock lock(mutex_);
    std::erase(lanes_, lane.get());
  }
  bedrock::LogIfFailed(bedrock::syscalls::eventfd_write(ended_, 1),
                       "the end of a ring's thread");
  // Without its ring the kernel may still write to the slots, so they stay.
  if (!ran.ok()) {
    bedrock::LogIfFailed(ran, "the memory of a thread's slots");
    absl::IgnoreLeak(lane.release());
  }
}

absl::Status RingServer::RunToEnd(Lane &lane, bool reported) {
  bool reader_reported = false;
  bool work_reported = false;
  bool ended = false;
  while (true) {
    lane.ContinueToRead();
    lane.AnswerEnded();
    lane.ReturnToCpu();
    lane.HandleInterrupts();
    lane.StartArrived();
    lane.StartWorkIfAsked(server_);
    ReportOnce(on_failure_, lane.ends().failure(), reported);
    ReportOnce(on_failure_, lane.ReaderFailed(), reader_reported);
    ReportOnce(on_failure_, lane.WorkFailed(), work_reported);
    if (lane.MetTheEnd() && !std::exchange(ended, true)) CancelAll();
    if (lane.AllEnded()) return absl::OkStatus();
    lane.AddFreeSlots(device_, payload_.bytes);
    if (absl::Status ran = lane.RunOnce(); !ran.ok()) {
      if (!reported) on_failure_(ran);
      return ran;
    }
  }
}

}  // namespace fusewire

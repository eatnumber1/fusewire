// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/ring_server.h"

#include <liburing.h>
#include <linux/fuse.h>
#include <sched.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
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
#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/debugging/leak_check.h"
#include "absl/functional/any_invocable.h"
#include "absl/functional/function_ref.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/blocking.h"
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
#include "fusewire/queued_first.h"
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

// IORING_NOP_TW (include/uapi/linux/io_uring.h, Linux v6.18), which liburing
// 2.15 does not have yet.
constexpr unsigned kNopByTaskWork = 1U << 4U;

// A kernel that has FUSE over io_uring has a NOP.
int OnlyInARing() { return -EOPNOTSUPP; }

// The number, in its CpuShare, of the thread that has a queue's first slots.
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
      SlotRequest &slot) override {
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
  // `all` is null, or the list of what comes to the thread's queues.
  OfThread(co::Io &ring, SlotEnds &slot_ends, OwnRequests &own, OwnFile &file,
           AfterForgets &others, size_t number, SharedList *absl_nullable all)
      : io(ring),
        ends(slot_ends),
        server(own, file, others),
        place(number),
        of_all(all) {}

  co::Io &io;
  SlotEnds &ends;
  OwnFirst server;
  // The queue's number among the thread's.
  const size_t place;
  // Not null if no other thread serves the queue. A slot whose request has come
  // is then here first, and never in `in_pages`.
  SharedList *const absl_nullable of_all;
  // The slots whose request has not started, but for those of `in_pages`.
  SharedList arrived;
  // Those of them whose data is in pages (SlotRequest::pages): the pages are in
  // the table of this thread's ring. So it alone serves them, and answers them,
  // for the kernel looks for the pages in the ring that the reply comes from
  // (fs/fuse/dev_uring.c:zero_copy_unregister, Linux v7.3).
  SharedList in_pages;
  // Those whose reply is made and not sent.
  SharedList answered;
  // How many the kernel has: empty, or with a request on its way to `arrived`.
  size_t fetching = 0;
  // How many of them it has got by no reply, but anew, once there could be
  // requests. It gives such a one no request that waited before
  // (fs/fuse/dev_uring.c:fuse_uring_do_register, Linux v6.18).
  size_t fetching_new = 0;
  // How many have a request that has started and is not answered.
  size_t started = 0;
  // Whether a reply that was never in `answered` was sent since the last turn.
  bool sent = false;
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

  // Has the thread of `by`, which has Claimed this, answer the request that has
  // come. `by` outlives the request.
  void Start(OfThread &by) {
    ++by.started;
    slot_.Start(by.io, by.server);
  }
  // After Start, on its thread: if the server has answered, lists this among
  // the replies, and returns true. Fetch is next. A reply that no other thread
  // can send it sends itself.
  bool Answer() {
    if (!slot_.TakeReply()) return false;
    OfThread &of = *of_.load(std::memory_order_relaxed);
    --of.started;
    if (slot_.pages().has_value()) {
      of.sent = true;
      Fetch(of);
      return true;
    }
    of_.store(nullptr, std::memory_order_relaxed);
    of.answered.Add(*this);
    return true;
  }
  // If a no-op has come, which nobody starts, makes its reply and returns true.
  // This is in no list.
  bool AnswerNoOp() {
    if (slot_.header().opcode != FUSE_NOTIFY_REPLY) return false;
    of_.store(nullptr, std::memory_order_relaxed);
    return slot_.TakeReply();
  }
  // Has the thread of `by` have this, which was on the list of all. Under the
  // queue's lock.
  void Claimed(OfThread &by) { of_.store(&by, std::memory_order_relaxed); }
  // Sends the reply, if there is one, and asks for the next request, for the
  // thread of `by`, which outlives it. This is in no list.
  void Fetch(OfThread &by) {
    of_.store(&by, std::memory_order_relaxed);
    ++by.fetching;
    slot_.Fetch(by.io);
  }
  // The first Fetch of a slot, if the kernel may have requests by now.
  void FetchAsNew(OfThread &by) {
    is_new_ = true;
    ++by.fetching_new;
    Fetch(by);
  }

  // For one that has just left OfThread::of_all: puts it on the list of its
  // queue. The queue's OfThread::place.
  size_t Sort() {
    OfThread &of = *of_.load(std::memory_order_relaxed);
    of.arrived.Add(*this);
    return of.place;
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
      if (std::exchange(served_.is_new_, false)) --of.fetching_new;
      if (status.ok()) {
        if (of.of_all != nullptr) {
          of.of_all->Add(served_);
          return;
        }
        bool in_pages = served_.slot_.pages().has_value();
        (in_pages ? of.in_pages : of.arrived).Add(served_);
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
  // Whether it is one of OfThread::fetching_new.
  bool is_new_ = false;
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
  Queue(uint16_t queue, size_t threads)
      : number(queue), shared(threads > 1), share(threads) {
    // As if they had stopped: nobody counts on one before its first turn.
    for (size_t t = kFirstThread + 1; t < threads; ++t) share.Stop(t);
  }

  // Has the thread `t` go on. Its lane may have ended by now.
  void Wake(size_t t) const {
    bedrock::LogIfFailed(bedrock::syscalls::eventfd_write(wakes[t], 1),
                         "a wake of another ring's thread");
  }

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
  // Whether it has more than one thread.
  const bool shared;
  // What wakes each of them, set before its first turn. Here and not with the
  // thread, which may end before the one that wakes it has written.
  std::array<bedrock::FileDescriptor, CpuShare::kMostThreads> wakes;
  absl::Mutex mutex;
  CpuShare share ABSL_GUARDED_BY(mutex);
  // If it is for zero copy. Set by the first thread before there are others.
  // Before the slots, which use it.
  std::optional<PayloadPool> pool;
  // How many slots it has been given.
  size_t places ABSL_GUARDED_BY(mutex) = 0;
  // Each stays where it is.
  std::vector<std::unique_ptr<Served>> slots ABSL_GUARDED_BY(mutex);
};

class RingServer::Lane {
 public:
  // `mount` is OwnRequests'.
  Lane(const bedrock::FileDescriptor &device, RequestServer &server,
       DeviceMessages &messages, const Place &place, dev_t mount, OwnFile &file)
      : device_(device),
        file_(file),
        thread_(place.number),
        cpu_(place.cpu),
        in_order_(server, messages, place.number,
                  server.wants_order() ? &queued_ : nullptr),
        requests_(mount),
        wake_(place.queues.front()->wakes.at(place.of_queue)),
        reader_(device, messages, place.number) {}

  Lane(const Lane &) = delete;
  Lane &operator=(const Lane &) = delete;
  Lane(Lane &&) = delete;
  Lane &operator=(Lane &&) = delete;
  // Not when the ring has failed: then the kernel keeps this and the queues.
  ~Lane() {
    for (Part &part : parts_) --part.queue.users;
  }

  // Makes the ring, for the queues of `place`, before AddFirstSlots.
  absl::Status Open(bedrock::BlockingPool &pool, const Place &place) {
    // The calls that the thread makes may change its umask, as in `pool`.
    RETURN_IF_ERROR(bedrock::syscalls::unshare(CLONE_FS));
    ASSIGN_OR_RETURN(wake_, bedrock::syscalls::eventfd(0));
    blocking_.emplace(*this, pool, inbox_);
    // The kernel says ENOMEM for its limit too
    // (io_uring/memmap.c:io_create_region, Linux v6.14 to v7.2).
    ASSIGN_OR_RETURN(
        ring_,
        co::Ring::Create(kRingEntries, *blocking_, wake_,
                         [this] { inbox_.FinishAnswered(); }),
        _ << "a thread's ring; without CAP_IPC_LOCK, some kernels (Linux 6.14 "
             "to 7.2) count those of all the user's processes against "
             "RLIMIT_MEMLOCK");
    // The first thread has made the pool, in MakePools. Without room for the
    // pages of each slot, a request that comes to this ring would fail.
    const std::optional<PayloadPool> &pages = place.queues.front()->pool;
    if (pages.has_value()) {
      RETURN_IF_ERROR(ring_->MakeBufferTable(static_cast<unsigned>(
          std::min<size_t>(pages->buffers(), co::Ring::kMostBuffers))));
    }
    for (Queue *absl_nonnull queue : place.queues) {
      ++queue->users;
      SharedList *all = queue->shared ? nullptr : &arrived_;
      parts_.emplace_back(*queue, place.of_queue, *ring_, ends_, requests_,
                          file_, in_order_, parts_.size(), all);
    }
    return absl::OkStatus();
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
      // MakePools has seen to their room.
      for (size_t i = 0; i < kSlotsOfQueue; ++i) {
        // Requests come once each queue has one slot.
        bool is_new = &part == &parts_.back() && i > 0;
        AddSlot(part, device, payload_size, is_new);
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
      // A reply since the mark has taken what waited, and the next mark tells.
      // With a request of the thread's own each time, that could take the slot
      // before each mark.
      if (std::exchange(part.hidden, false) && !Shows(part.mine.place)) {
        part.take = true;
      }
      CpuShare::More more = NeedsSlot(part);
      if (more == CpuShare::More::kHeld) {
        // The kernel gives its slot what waits.
        SendReplies(part);
      } else if (more == CpuShare::More::kNew) {
        if (!AddSlot(part, device, payload_size, /*is_new=*/true)) {
          LOG_FIRST_N(WARNING, 1)
              << "Each slot of a queue serves a request, and it can't have "
                 "more. Others wait until one is answered.";
          queued_.GiveUp(part.mine.place);
          continue;
        }
        part.take = true;
        look_ = true;
        // The next RunOnce hands it over and returns.
        Wake();
      } else if (std::exchange(part.take, false)) {
        if (!TakeWaiting(part.queue)) queued_.GiveUp(part.mine.place);
      }
    }
  }

  // What RequestServer::AfterQueued asks for, as in formal/ring_wait.tla. Each
  // does nothing while no request waits for others.
  //
  // Right after RunOnce, before anything is sent: if the mark is back, looks at
  // what the slots then tell. A queue that tells nothing gets a request of the
  // thread's own, whose reply takes what waits, unless it has another reply now
  // (AddFreeSlots).
  void LookAfterMark() {
    if (!std::exchange(mark_is_back_, false)) return;
    queued_.MarkIsBack(
        parts_.size(), [this](size_t queue) { return Shows(queue); },
        [this](size_t queue) {
          parts_[queue].hidden = true;
          look_ = true;
        });
  }
  // After StartArrived: lets those go on that have nothing before them.
  void LetWaitersGo() {
    if (queued_.any()) queued_.LetGo();
  }
  // Last before RunOnce: sends the next mark, if one would tell something. It
  // comes back behind all that had a slot by then, as the ring takes what it is
  // given before it does any of that, and that in the order in which it came
  // (io_uring/io_uring.c:__io_run_local_work, Linux v6.18).
  void SendMark() {
    if (!queued_.any()) return;
    // AddFreeSlots may have given a queue up.
    queued_.LetGo();
    if (mark_.has_value() ||
        !queued_.WantsMark([this](size_t queue) { return Shows(queue); })) {
      return;
    }
    queued_.MarkSent();
    mark_.emplace(prepare_mark_, OnlyInARing, mark_finished_);
    if (std::optional<int> answer = ring_->Submit(*mark_)) MarkEnded(*answer);
  }
  // What a mark failed with. Without it those that wait would do so for ever.
  const absl::Status &MarkFailed() const { return mark_failed_; }

  // Has the thread take the requests that wait, for the own file is there now.
  // From any thread, once.
  void FileIsThere() {
    file_is_new_ = true;
    Wake();
  }

  // Has the other threads of each queue count on this one. Its first turn has
  // to follow.
  void Join() {
    for (Part &part : parts_) {
      // StartArrived may have no turn for it, and nobody counts on this one.
      if (!part.queue.shared) continue;
      absl::MutexLock lock(part.queue.mutex);
      part.queue.share.Run(part.number);
    }
  }

  // Starts the coroutine of each request that has come, the oldest first: one
  // queue after another would pass a RELEASE that came before an OPEN. Sends
  // the replies to those that end at once, and AnswerEnded's. Not from a
  // coroutine.
  void StartArrived() {
    StartFromAll();
    for (Part &part : parts_) {
      // Other threads may have left something.
      if (!part.queue.shared && part.mine.answered.empty()) continue;
      // It ends with the first look that finds no request, or no no-op held.
      // Each look that finds one takes a no-op, and only a call of this or
      // another thread adds one, which answers a request.
      while (TakeTurn(part) && OneWaited(part)) {
      }
    }
    // The wait for the device may have ended in LeaveForCall or OneWaited. With
    // a message there RunOnce does not know of it.
    if (reads_) reader_.WaitAgain(*ring_);
    if (reader_.woken()) Wake();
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
  void ReadDevice() { reads_ = true; }
  // Goes on with that, if it has started. After RunOnce and before
  // HandleInterrupts, and not from a coroutine. The kernel interrupts a request
  // only once it has sent it, which it does while this thread is in the ring
  // (fs/fuse/dev_uring.c:fuse_uring_send, Linux v6.18), and RunOnce has handled
  // all that was sent. So nothing between the two enters the ring, unless it
  // handles the completions of the slots itself, as LeaveForCall does.
  void ContinueToRead() {
    if (reads_) reader_.Continue(*ring_);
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
    if (reader_.in_flight() || mark_.has_value()) return false;
    if (Works()) return false;
    if (absl::c_any_of(parts_, [](const Part &part) {
          return part.mine.fetching != 0 || part.mine.started != 0;
        })) {
      return false;
    }
    // Not if a wake for the list is on its way: the next RunOnce returns for
    // it, and a shared queue then gets its turn, whose End has this wait again.
    bool stopped = true;
    for (Part &part : parts_) {
      absl::MutexLock lock(part.queue.mutex);
      stopped &= part.queue.share.Stop(part.number);
    }
    return stopped;
  }

 private:
  // Makes the calls that a ring can't, if the thread may block, and gives the
  // others to the pool.
  class Calls final : public co::Io {
   public:
    // All outlive this.
    Calls(Lane &lane, bedrock::BlockingPool &pool, co::Inbox &inbox)
        : lane_(lane), pool_(pool, inbox) {}
    Calls(const Calls &) = delete;
    Calls &operator=(const Calls &) = delete;
    Calls(Calls &&) = delete;
    Calls &operator=(Calls &&) = delete;
    ~Calls() override;

    std::optional<int> Submit(co::Operation &operation) override {
      bool leaves = bedrock::BlockOnPurpose(
          "locks that are held only for a few lists, and a ring that it does "
          "not wait for",
          [this] { return lane_.LeaveForCall(); });
      if (!leaves) return pool_.Submit(operation);
      int answer = bedrock::BlockOnPurpose(
          "the thread has only this request, and another serves the rest",
          [&operation] { return Make(operation); });
      bedrock::BlockOnPurpose("a lock that is held only for a few lists",
                              [this] { lane_.ComeBack(); });
      return answer;
    }
    // One that the thread makes itself has ended by now.
    void Cancel(co::Operation &operation) override { pool_.Cancel(operation); }
    co::Inbox &inbox() override { return pool_.inbox(); }

   private:
    // Not inline: work.txt names it.
    ABSL_ATTRIBUTE_NOINLINE static int Make(co::Operation &operation) {
      return operation.Call();
    }

    Lane &lane_;
    co::PoolIo pool_;
  };

  // A queue, and what this thread has of it.
  struct Part {
    // OfThread's, but for the first two.
    Part(Queue &of, size_t thread, co::Io &io, SlotEnds &ends, OwnRequests &own,
         OwnFile &file, AfterForgets &others, size_t place,
         SharedList *absl_nullable all)
        : queue(of),
          number(thread),
          mine(io, ends, own, file, others, place, all) {}

    Queue &queue;
    // The thread's in the queue's CpuShare.
    const size_t number;
    OfThread mine;
    // Whether TakeWaiting has to follow, once a slot is free: it has a slot
    // more, or the own file is new.
    bool take = false;
    // Whether the last mark showed nothing of the queue (LookAfterMark).
    bool hidden = false;
  };

  // Does StartArrived's work for the queues that no other thread serves: one
  // turn for those that came to one queue in a row.
  void StartFromAll() {
    std::optional<size_t> turn;
    while (Served *slot = TakeFrom(arrived_)) {
      size_t place = slot->Sort();
      if (turn.has_value() && *turn != place) TakeTurn(parts_[*turn]);
      turn = place;
    }
    if (turn.has_value()) TakeTurn(parts_[*turn]);
  }

  // Whether the thread is to make a call itself that blocks. Then nothing can
  // come to it meanwhile, and another thread serves the rest. ComeBack has to
  // follow. In a coroutine.
  bool LeaveForCall() {
    Part &part = parts_.front();
    Queue &queue = part.queue;
    OfThread &mine = part.mine;
    // The reader and the server's work need the thread. With none of them, and
    // one request that has started, the call is that one's.
    if (mine.started != 1 || reader_.serves() || Works()) {
      return false;
    }
    size_t noops = NoOpsForCall(part);
    if (noops == 0) return false;
    FillSlots(part, noops);
    // It can't leave those to another.
    if (!mine.in_pages.empty()) return false;
    CpuShare::Given given;
    {
      absl::MutexLock lock(queue.mutex);
      // Its slot is the request's.
      given = queue.share.Give(part.number, {.arrived = mine.arrived,
                                             .answered = mine.answered,
                                             .has_free_slot = MayGetMore(mine),
                                             .open = mine.started,
                                             .woken_to_read = reader_.woken()});
    }
    if (given.wake.has_value()) queue.Wake(*given.wake);
    if (given.call) reader_.LeaveToOthers();
    return given.call;
  }
  void ComeBack() {
    Part &part = parts_.front();
    absl::MutexLock lock(part.queue.mutex);
    part.queue.share.Back(part.number);
  }

  // How many no-ops fill the slots of `part` at most, or 0 if its thread is to
  // make no call.
  static size_t NoOpsForCall(Part &part) {
    Queue &queue = part.queue;
    absl::MutexLock lock(queue.mutex);
    // Its one request is the one that calls.
    if (!queue.share.MayCall(part.number, 0)) return 0;
    // With one for each slot of the queue, none is left empty. One more is for
    // the wait.
    return queue.slots.size() + 1;
  }
  // Has the kernel send a no-op to each empty slot of `part`, and ends the wait
  // for the device. The kernel may give a no-op to another thread's slot, or a
  // program's request to this thread's. So it has the kernel send `noops` of
  // them at most, and a slot may still be empty then.
  void FillSlots(Part &part, size_t noops) {
    OfThread &mine = part.mine;
    reader_.CancelWait(*ring_);
    // Those that have not come. One that comes later is answered at once.
    size_t asked = 0;
    while (noops != 0 && MayGetMore(mine)) {
      if (mine.fetching != 0 && !CanFill(part.queue)) return;
      size_t more = std::min(mine.fetching, noops);
      asked += AskForNoOps(more);
      // With no empty slot the round is for the wait.
      noops -= std::max<size_t>(more, 1);
      // RunOnce fails then too, and ends the thread.
      bedrock::LogIfFailed(ring_->FinishFunctions(), "a look at a ring");
      asked -= HoldNoOps(part, asked);
    }
  }
  // Whether the ring may still have something for the thread: a slot of its own
  // is empty, or it waits for the device.
  bool MayGetMore(const OfThread &mine) const {
    return mine.fetching != 0 || reader_.waits();
  }
  // The number of a no-op. The kernel finds the slot of a reply by it, so no
  // two threads of a queue have the same
  // (fs/fuse/dev_uring.c:fuse_uring_commit_fetch, Linux v6.18).
  uint64_t NextNoOp() {
    return (noops_++ * CpuShare::kMostThreads) + parts_.front().number;
  }
  // How many of `count` the kernel took.
  size_t AskForNoOps(size_t count) {
    size_t asked = 0;
    for (size_t i = 0; i < count; ++i) {
      if (TakeWaitingRequest(device_, OwnFile::kNode, NextNoOp()).ok()) ++asked;
    }
    return asked;
  }
  // Answers the no-ops that have arrived, `most` of them. Their slots wait
  // until a thread of the queue needs one. How many there were.
  static size_t HoldNoOps(Part &part, size_t most) {
    OfThread &mine = part.mine;
    size_t held = 0;
    absl::MutexLock lock(part.queue.mutex);
    SharedList arrived = std::exchange(mine.arrived, {});
    while (Served *slot = TakeFrom(arrived)) {
      if (held != most && slot->AnswerNoOp()) {
        ++held;
        part.queue.share.Hold(*slot);
      } else {
        mine.arrived.Add(*slot);
      }
    }
    return held;
  }
  // Whether the kernel can send a no-op to `queue`: it goes to the queue of the
  // CPU that the thread runs on, and needs a regular file.
  bool CanFill(const Queue &queue) const {
    return sched_getcpu() == queue.number && file_.known();
  }

  // The next slot whose request the thread is to start. Null if there is none:
  // then the queue's share was asked for one.
  static SharedSlot *absl_nullable NextOf(Queue &queue, Part &part)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(queue.mutex) {
    OfThread &mine = part.mine;
    if (Served *slot = TakeFrom(mine.in_pages)) return slot;
    return queue.share.Claim(part.number, mine.arrived, mine.answered);
  }

  // Starts all that has come to the queue of `part`, and sends the replies. It
  // lets go of the lock around each coroutine, and sends without it. Whether
  // OneWaited is worth a look: there are replies, and a no-op is held.
  bool TakeTurn(Part &part) {
    Queue &queue = part.queue;
    OfThread &mine = part.mine;
    queue.mutex.lock();
    // Another thread may have left it the reading of the device.
    if (queue.share.Run(part.number)) reader_.ReadNext();
    while (SharedSlot *claimed = NextOf(queue, part)) {
      auto &slot = static_cast<Served &>(*claimed);
      slot.Claimed(mine);
      std::optional<uint64_t> unique =
          std::exchange(slot.interrupted, std::nullopt);
      queue.mutex.unlock();
      // CancelAll may have passed while the slot was nobody's.
      if (cancel_all_) unique = slot.slot().header().unique;
      if (unique.has_value()) slot.slot().Interrupt(*unique);
      slot.Start(mine);
      if (!slot.Answer()) waiting_.Add(slot);
      queue.mutex.lock();
    }
    // Still under the lock of the Claim that found none, so this never asks to
    // claim again. It gives the thread all replies, or leaves them to another.
    CpuShare::Ended ended =
        queue.share.End(part.number, mine.answered, mine.started, mine.fetching)
            .value_or(CpuShare::Ended{});
    queue.mutex.unlock();
    bool sends = std::exchange(mine.sent, false) || !mine.answered.empty();
    bool look = ended.held && sends;
    SendReplies(part);
    // ContinueToRead is next then, after the replies.
    if (ended.read_again) Wake();
    if (mine.fetching == 0) look_ = true;
    return look;
  }
  // Hands the kernel the replies that TakeTurn sent. Whether a request came to
  // one of their slots at once: then it had waited for a slot, and the queue
  // gets one more that a no-op has. Else the slots that no-ops have filled for
  // a call would stay so, and a thread would get few requests at a time.
  bool OneWaited(Part &part) {
    OfThread &mine = part.mine;
    // RunOnce fails then too, and ends the thread.
    bedrock::LogIfFailed(ring_->FinishFunctions(), "a look at a ring");
    if (mine.arrived.empty() && mine.in_pages.empty()) return false;
    absl::MutexLock lock(part.queue.mutex);
    part.queue.share.Release(mine.answered);
    return true;
  }
  static void SendReplies(Part &part) {
    while (Served *slot = TakeFrom(part.mine.answered)) slot->Fetch(part.mine);
  }

  // Whether each slot of the queue of `part` serves a request or a call, and
  // what to do then. With kHeld there is a reply to send.
  static CpuShare::More NeedsSlot(Part &part) {
    OfThread &mine = part.mine;
    absl::MutexLock lock(part.queue.mutex);
    return part.queue.share.NeedsSlot(part.number, mine.fetching + mine.started,
                                      mine.started, mine.answered);
  }

  // A place for the pages of one slot more of `queue`, in the tables of all
  // rings that the slot may come to. Nullopt if the queue can't have more: only
  // one with a pool can't.
  std::optional<size_t> TakePlace(Queue &queue) {
    absl::MutexLock lock(queue.mutex);
    // The threads of a shared queue have no other.
    size_t place = queue.shared ? queue.places : places_;
    if (queue.pool.has_value() && (queue.places >= queue.pool->buffers() ||
                                   place >= co::Ring::kMostBuffers)) {
      return std::nullopt;
    }
    ++queue.places;
    ++places_;
    return place;
  }

  // False if the queue of `part` can't have more. `is_new` says whether the
  // kernel may have requests by now.
  bool AddSlot(Part &part, const bedrock::FileDescriptor &device,
               size_t payload_size, bool is_new) {
    Queue &queue = part.queue;
    std::optional<size_t> place = TakePlace(queue);
    if (!place.has_value()) return false;
    auto slot =
        queue.pool.has_value()
            ? std::make_unique<Served>(device, queue.number, *queue.pool,
                                       static_cast<uint16_t>(*place))
            : std::make_unique<Served>(device, queue.number, payload_size);
    if (is_new) {
      slot->FetchAsNew(part.mine);
    } else {
      slot->Fetch(part.mine);
    }
    absl::MutexLock lock(queue.mutex);
    queue.slots.push_back(std::move(slot));
    queue.share.SetOpen(part.number, part.mine.fetching);
    return true;
  }

  // Has a free slot of `queue` take a request that found none. False if it
  // can't.
  bool TakeWaiting(const Queue &queue) {
    if (CanFill(queue) &&
        TakeWaitingRequest(device_, OwnFile::kNode, NextNoOp()).ok()) {
      return true;
    }
    absl::Status asked = requests_.Ask(queue.number);
    bedrock::LogIfFailed(asked, "a slot for a request that waits");
    return asked.ok();
  }

  // Whether the queue has a slot in the kernel that it got by a reply, or
  // before there were requests. Of a mark that is back: then no request from
  // before the mark waits there.
  bool Shows(size_t queue) const {
    const OfThread &mine = parts_[queue].mine;
    return mine.fetching > mine.fetching_new;
  }
  // Takes the answer to the mark.
  void MarkEnded(int result) {
    mark_.reset();
    mark_is_back_ = true;
    if (result < 0) mark_failed_ = bedrock::ErrnoToStatus(-result, "a mark");
  }

  // Once the own file is new: a request may have waited from before, when it
  // could not be asked for.
  void LookForNewFile() {
    if (!file_is_new_.load()) return;
    file_is_new_ = false;
    for (Part &part : parts_) part.take = true;
    look_ = true;
  }

  // Whether the server's own work is under way.
  bool Works() { return work_.has_value() && !work_->request.result(); }

  // How the reader of the device ended. OK while it has not.
  absl::Status ReaderEnded() const { return reader_.ended(); }

  const bedrock::FileDescriptor &device_;
  OwnFile &file_;
  const size_t thread_;
  const int cpu_;
  // Only with RequestServer::wants_order.
  QueuedFirst queued_;
  AfterForgets in_order_;
  // The queues are this thread's, so what it asks for comes to it.
  OwnRequests requests_;
  // Of its first queue.
  bedrock::FileDescriptor &wake_;
  // What other threads answered.
  co::Inbox inbox_{[this] { Wake(); }};
  // Set by Open.
  std::optional<Calls> blocking_;
  absl_nullable std::unique_ptr<co::Ring> ring_;
  SlotEnds ends_;
  // Those whose coroutine has started and not ended, or has ended within the
  // RunOnce that runs.
  SharedList waiting_;
  // Whether AddFreeSlots has to look at the queues: one had no free slot after
  // a turn, or a slot was added.
  bool look_ = false;
  // OfThread::of_all.
  SharedList arrived_;
  // Each stays where it is, for its slots know it.
  std::deque<Part> parts_;
  // The last one.
  std::optional<PoolMaking> making_;
  // How many places of the ring's table of buffers the slots have.
  size_t places_ = 0;
  // What `mark_` refers to.
  absl::AnyInvocable<void(co::RingEntry &)> prepare_mark_ =
      [](co::RingEntry &entry) {
        io_uring_prep_nop(&entry.sqe);
        // It completes by task work, and not at once.
        entry.sqe.nop_flags = kNopByTaskWork;
      };
  absl::AnyInvocable<void(int)> mark_finished_ = [this](int result) {
    MarkEnded(result);
  };
  // The mark that is on its way.
  std::optional<co::FunctionOperation> mark_;
  bool mark_is_back_ = false;
  absl::Status mark_failed_;
  // How many no-ops it has asked for.
  uint64_t noops_ = 0;
  // Does nothing unless the thread reads the device (ReadDevice).
  DeviceReader reader_;
  bool reads_ = false;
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

RingServer::Lane::Calls::~Calls() = default;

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
  if (server_.wants_order() && (plan.size() != 1 || plan[0].threads != 1)) {
    return absl::InvalidArgumentError(
        "requests are served in order by one thread alone");
  }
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
  BeginWork(places.size());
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
  bedrock::LogIfFailed(WaitForStart(), "fewer threads than planned");
}

void RingServer::BeginWork(size_t first) {
  absl::MutexLock lock(mutex_);
  // A thread that has it makes no call itself. So not the first one of a queue
  // if there is another, and of those the one that is woken last.
  bool others = absl::c_any_of(lanes_, [&](const Lane *absl_nonnull lane) {
    return lane->thread() == first;
  });
  for (Lane *lane : lanes_) {
    if (lane->thread() == (others ? first : 0)) lane->AskForWork();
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
  auto lane = std::make_unique<Lane>(device_, server_, messages_, place, mount_,
                                     own_file_);
  if (absl::Status opened = lane->Open(pool_, place); !opened.ok()) {
    Started(opened);
    return;
  }
  // The others get slots only as they send replies.
  bool has_first_slots = place.of_queue == kFirstThread;
  if (server_.zero_copy() && !payload_.exact) {
    // The kernel would cut a pool into buffers of another size.
    LOG_FIRST_N(INFO, 1) << "Reads and writes are copied: the largest write is "
                            "smaller than the pages of a request";
  } else if (server_.zero_copy() && has_first_slots) {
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
  lane->Join();
  Started(started);

  // Its end is no failure of the start, which is about the queues.
  if (started.ok()) lane->ReadDevice();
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
  bool mark_reported = false;
  bool ended = false;
  while (true) {
    lane.LookAfterMark();
    lane.ContinueToRead();
    lane.AnswerEnded();
    lane.ReturnToCpu();
    lane.HandleInterrupts();
    lane.StartArrived();
    lane.LetWaitersGo();
    lane.StartWorkIfAsked(server_);
    ReportOnce(on_failure_, lane.ends().failure(), reported);
    ReportOnce(on_failure_, lane.ReaderFailed(), reader_reported);
    ReportOnce(on_failure_, lane.WorkFailed(), work_reported);
    ReportOnce(on_failure_, lane.MarkFailed(), mark_reported);
    if (lane.MetTheEnd() && !std::exchange(ended, true)) CancelAll();
    if (lane.AllEnded()) return absl::OkStatus();
    lane.AddFreeSlots(device_, payload_.bytes);
    lane.SendMark();
    if (absl::Status ran = lane.RunOnce(); !ran.ok()) {
      if (!reported) on_failure_(ran);
      return ran;
    }
  }
}

}  // namespace fusewire

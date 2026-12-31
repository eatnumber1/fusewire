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
#include "fusewire/device_messages.h"
#include "fusewire/own_file.h"
#include "fusewire/own_requests.h"
#include "fusewire/payload_pool.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"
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

// Has `own` and `file` answer their requests of one queue, and `others` serve
// the rest. Sets `none_free` when all slots of the queue serve one. All four
// outlive this.
class OwnFirst final : public SlotServer {
 public:
  OwnFirst(OwnRequests &own, OwnFile &file, AfterForgets &others,
           bool &none_free)
      : own_(own), file_(file), others_(others), none_free_(none_free) {}
  OwnFirst(const OwnFirst &) = delete;
  OwnFirst &operator=(const OwnFirst &) = delete;
  OwnFirst(OwnFirst &&) = delete;
  OwnFirst &operator=(OwnFirst &&) = delete;
  ~OwnFirst() override = default;

  // No coroutine, so that a request costs no other than the server's.
  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> Serve(
      RingSlot &slot) override {
    ++serving_;
    if (AllServe()) none_free_ = true;
    if (own_.IsOurs(slot.header())) return OwnRequests::Answer(slot);
    if (file_.IsOurs(slot.header(), slot.payload())) return file_.Answer(slot);
    return others_.Serve(slot);
  }
  // A coroutine of Serve has ended.
  void Answered() { --serving_; }

  // The queue has a slot more.
  void AddSlot() { ++slots_; }
  // Whether no slot is free.
  bool AllServe() const { return serving_ == slots_; }

 private:
  OwnRequests &own_;
  OwnFile &file_;
  AfterForgets &others_;
  bool &none_free_;
  size_t slots_ = 0;
  size_t serving_ = 0;
};

// The coroutine that reads the device.
struct Reader {
  Reader(co::Io &io, DeviceMessages &messages, size_t thread)
      : request(io, messages.Serve(thread)) {}

  co::Request<absl::Status> request;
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

class Served;

// How the slots of a thread ended that have.
class SlotEnds {
 public:
  // The thread has a slot more.
  void AddSlot() { ++running_; }
  // One has ended with `status`.
  void Add(const absl::Status &status) {
    --running_;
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
  // Whether all have ended.
  bool all() const { return running_ == 0; }

 private:
  size_t running_ = 0;
  absl::Status first_;
  absl::Status failure_;
  bool met_the_end_ = false;
};

// Slots of a thread that are linked through themselves, the oldest first. A
// slot is in one such list at most: it gets no request before the one that it
// has is answered. No std::vector, which may grow where a coroutine adds
// (@bedrock//tools/bounded).
class SlotList {
 public:
  // `slot` is in no list.
  void Add(Served &slot);
  // Takes the oldest, if there is one.
  Served *absl_nullable Take();

 private:
  Served *absl_nullable first_ = nullptr;
  Served *absl_nullable last_ = nullptr;
};

// What the slots of a thread share. The members outlive them.
struct SlotsOfThread {
  co::Io &io;
  SlotEnds &ends;
  // The slots that have a request whose coroutine has not started.
  SlotList &arrived;
};

// A slot of a queue. `server` and what is in `thread` outlive it.
class Served final : public SlotOwner {
 public:
  Served(const SlotsOfThread &thread, const bedrock::FileDescriptor &device,
         uint16_t queue, size_t payload_size, OwnFirst &server)
      : thread_(thread),
        server_(server),
        slot_(device, queue, payload_size, *this) {}
  // With RingSlot's `pool` and `place`.
  Served(const SlotsOfThread &thread, const bedrock::FileDescriptor &device,
         uint16_t queue, PayloadPool &pool, uint16_t place, OwnFirst &server)
      : thread_(thread),
        server_(server),
        slot_(device, queue, pool, place, *this) {}

  void Fetched(RingSlot & /*slot*/, const absl::Status &status) override {
    if (status.ok()) {
      thread_.arrived.Add(*this);
    } else {
      thread_.ends.Add(status);
    }
  }

  // Has the server answer the request that has come.
  void Start() { slot_.Start(thread_.io, server_); }
  // After Start: if the server has answered, sends the reply, asks for the next
  // request and returns true.
  bool Answer() {
    if (!slot_.TakeReply()) return false;
    // The server never saw a request of the kernel's own.
    if (slot_.header().opcode != FUSE_NOTIFY_REPLY) server_.Answered();
    slot_.Fetch(thread_.io);
    return true;
  }

  RingSlot &slot() { return slot_; }

 private:
  // For its `next_`.
  friend class SlotList;

  const SlotsOfThread thread_;
  // The one after this in the SlotList that this is in.
  Served *absl_nullable next_ = nullptr;
  OwnFirst &server_;
  RingSlot slot_;
};

void SlotList::Add(Served &slot) {
  slot.next_ = nullptr;
  (first_ == nullptr ? first_ : last_->next_) = &slot;
  last_ = &slot;
}

Served *absl_nullable SlotList::Take() {
  Served *slot = first_;
  if (slot != nullptr) first_ = slot->next_;
  return slot;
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

  // Makes the ring.
  absl::Status Open(bedrock::BlockingPool &pool) {
    ASSIGN_OR_RETURN(wake_, bedrock::syscalls::eventfd(0));
    blocking_.emplace(pool, inbox_);
    ASSIGN_OR_RETURN(ring_,
                     co::Ring::Create(kRingEntries, *blocking_, wake_,
                                      [this] { inbox_.FinishAnswered(); }));
    return absl::OkStatus();
  }

  // Has this serve `queue`. Before AddFirstSlots.
  void Add(uint16_t queue) {
    queues_.emplace_back(queue, requests_, file_, in_order_, look_);
  }

  // Readies its queues for zero copy, as many as the kernel lets and the ring
  // has places for. The others copy, with memory of their own for each slot.
  // Fails if the ring does, or if the kernel has made a queue that can't copy
  // and then refused its pool. The kernel may still write to this then.
  absl::Status MakePools(const bedrock::FileDescriptor &device,
                         size_t payload_size) {
    absl::Status made = ring_->MakeBufferTable(co::Ring::kMostBuffers);
    size_t places = co::Ring::kMostBuffers;
    for (Queue &queue : queues_) {
      if (!made.ok() || places < kSlotsOfQueue) break;
      places -= kSlotsOfQueue;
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
  void AddFirstSlots(const bedrock::FileDescriptor &device, size_t payload_size)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    for (Queue &queue : queues_) {
      for (size_t i = 0; i < kSlotsOfQueue; ++i) {
        AddSlot(queue, device, payload_size);
      }
    }
  }

  // Gives each queue whose slots all serve a request one more. After RunOnce.
  void AddFreeSlots(const bedrock::FileDescriptor &device, size_t payload_size)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    if (cancel_all_) return;
    LookForNewFile();
    if (!look_) return;
    look_ = false;
    for (Queue &queue : queues_) {
      if (queue.server.AllServe()) {
        if (!HasRoom(queue)) {
          LOG_FIRST_N(WARNING, 1)
              << "Each slot of a queue serves a request, and it can't have "
                 "more. Others wait until one is answered.";
          continue;
        }
        AddSlot(queue, device, payload_size);
        queue.take = true;
        look_ = true;
        // The next RunOnce hands it over and returns.
        Wake();
      } else if (std::exchange(queue.take, false)) {
        TakeWaiting(queue, device);
      }
    }
  }

  // Has the thread take the requests that wait, for the own file is there now.
  // From any thread, once.
  void FileIsThere() {
    file_is_new_ = true;
    Wake();
  }

  // Starts the coroutine of each request that has come, the oldest first, and
  // answers those that end at once. Not from a coroutine.
  void StartArrived() {
    while (Served *slot = arrived_.Take()) {
      slot->Start();
      if (!slot->Answer()) waiting_.Add(*slot);
    }
  }

  // Answers the requests whose server has answered since. After RunOnce, where
  // alone a coroutine that waits goes on, and before HandleInterrupts. Not from
  // a coroutine.
  void AnswerEnded() {
    SlotList waited = std::exchange(waiting_, {});
    while (Served *slot = waited.Take()) {
      if (!slot->Answer()) waiting_.Add(*slot);
    }
  }

  // Starts to read what the device says beside the ring.
  void ReadDevice() {
    reader_.emplace(*ring_, messages_, thread_);
    reader_->request.Start();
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
  void Interrupt(uint64_t unique) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    {
      absl::MutexLock lock(mutex_);
      if (absl::c_none_of(slots_, [unique](const RingSlot *absl_nonnull slot) {
            return slot->Has(unique);
          })) {
        return;
      }
      interrupts_.push_back(unique);
      has_interrupts_ = true;
    }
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
  void HandleInterrupts() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    for (uint64_t unique : TakeInterrupts()) {
      for (const Queue &queue : queues_) {
        for (const std::unique_ptr<Served> &slot : queue.slots) {
          slot->slot().Interrupt(unique);
        }
      }
    }
    if (!cancel_all_) return;
    for (const Queue &queue : queues_) {
      for (const std::unique_ptr<Served> &slot : queue.slots) {
        slot->slot().Interrupt(slot->slot().header().unique);
      }
    }
    if (work_.has_value()) work_->request.Cancel();
  }

  // How the slots ended that have.
  const SlotEnds &ends() const { return ends_; }
  // What stopped the reader of the device, if that was not the connection's
  // end.
  absl::Status ReaderFailed() {
    absl::Status ended = ReaderEnded();
    return IsEnd(ended) ? absl::OkStatus() : ended;
  }
  // What the server's own work failed with, if it was not cancelled.
  absl::Status WorkFailed() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    if (!work_.has_value()) return absl::OkStatus();
    absl::Status ended = work_->request.result().value_or(absl::OkStatus());
    if (bedrock::StatusToErrno(ended) == ECANCELED && cancel_all_) {
      return absl::OkStatus();
    }
    return ended;
  }
  // Whether a slot or the reader has met the connection's end.
  bool MetTheEnd() { return ends_.met_the_end() || IsEnd(ReaderEnded()); }
  bool AllEnded() {
    if (reader_.has_value() && !reader_->request.result().has_value()) {
      return false;
    }
    if (work_.has_value() && !work_->request.result().has_value()) return false;
    return ends_.all();
  }

 private:
  // One of the kernel's queues, and its slots.
  struct Queue {
    // OwnFirst's.
    Queue(uint16_t queue, OwnRequests &own, OwnFile &file, AfterForgets &others,
          bool &none_free)
        : number(queue), server(own, file, others, none_free) {}

    uint16_t number;
    OwnFirst server;
    // If it is for zero copy. Before the slots, which use it.
    std::optional<PayloadPool> pool;
    std::vector<std::unique_ptr<Served>> slots;
    // Whether TakeWaiting has to follow, once a slot is free: it has a slot
    // more, or the own file is new.
    bool take = false;
  };

  // Whether `queue` may have a slot more. One without a pool always may.
  bool HasRoom(const Queue &queue) const {
    return !queue.pool.has_value() ||
           (queue.slots.size() < queue.pool->buffers() &&
            places_ < co::Ring::kMostBuffers);
  }

  // `queue` HasRoom.
  void AddSlot(Queue &queue, const bedrock::FileDescriptor &device,
               size_t payload_size) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    SlotsOfThread thread = {.io = *ring_, .ends = ends_, .arrived = arrived_};
    queue.slots.push_back(
        queue.pool.has_value()
            ? std::make_unique<Served>(thread, device, queue.number,
                                       *queue.pool, places_++, queue.server)
            : std::make_unique<Served>(thread, device, queue.number,
                                       payload_size, queue.server));
    queue.server.AddSlot();
    ends_.AddSlot();
    {
      absl::MutexLock lock(mutex_);
      slots_.push_back(&queue.slots.back()->slot());
    }
    queue.slots.back()->slot().Fetch(*ring_);
  }

  // Has a free slot of `queue` take a request that found none.
  void TakeWaiting(const Queue &queue, const bedrock::FileDescriptor &device) {
    // The cheap way needs a regular file, and the kernel puts what it asks for
    // on the queue of this CPU.
    if (sched_getcpu() == queue.number && file_.known() &&
        TakeWaitingRequest(device, OwnFile::kNode, taken_++).ok()) {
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
    for (Queue &queue : queues_) queue.take = true;
    look_ = true;
  }

  // How the reader of the device ended. OK while it has not.
  absl::Status ReaderEnded() {
    if (!reader_.has_value()) return absl::OkStatus();
    return reader_->request.result().value_or(absl::OkStatus());
  }

  std::vector<uint64_t> TakeInterrupts()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    if (!has_interrupts_) return {};
    absl::MutexLock lock(mutex_);
    has_interrupts_ = false;
    return std::exchange(interrupts_, {});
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
  SlotList arrived_;
  // Those whose coroutine has started and not ended, or has ended within the
  // RunOnce that runs.
  SlotList waiting_;
  // Whether AddFreeSlots has to look at the queues: a slot was the last free
  // one, or was added.
  bool look_ = false;
  // Each stays where it is, for its slots know its server.
  std::deque<Queue> queues_;
  // The last one.
  std::optional<PoolMaking> making_;
  // How many places of the ring's table of buffers the slots have.
  uint16_t places_ = 0;
  // How often TakeWaiting has asked.
  uint64_t taken_ = 0;
  std::optional<Reader> reader_;
  std::atomic<bool> work_asked_ = false;
  std::atomic<bool> file_is_new_ = false;
  std::optional<Work> work_;
  absl::Mutex mutex_;
  // Those of all of queues_, for other threads.
  std::vector<const RingSlot *> slots_ ABSL_GUARDED_BY(mutex_);
  std::vector<uint64_t> interrupts_ ABSL_GUARDED_BY(mutex_);
  // Whether there are any. It changes under mutex_, and the thread reads it
  // without that after each RunOnce. One that it misses has a Wake to come.
  std::atomic<bool> has_interrupts_ = false;
  // Stays set: a slot may still get a request after this. The kernel wakes the
  // reader of the device before it stops the ring's queues
  // (fs/fuse/dev.c:fuse_abort_conn, Linux v6.18).
  std::atomic<bool> cancel_all_ = false;
};

absl::Status RingServer::Open(size_t threads) {
  ASSIGN_OR_RETURN(ended_, bedrock::syscalls::eventfd(0));
  return messages_.Open(threads);
}

absl::Status RingServer::Start(std::span<const RingThread> plan) {
  RETURN_IF_ERROR(Open(plan.size()));
  for (size_t number = 0; number < plan.size(); ++number) {
    const RingThread &thread = plan[number];
    // WaitForStart gives what it fails with.
    if (!StartThread(thread.queues, number, thread.cpu).ok()) break;
  }
  return WaitForStart();
}

absl::Status RingServer::MakeOwnFile(bedrock::FileDescriptor copy) {
  return own_file_.Start(std::move(copy), [this] { OwnFileIsThere(); });
}

void RingServer::OwnFileIsThere() {
  absl::MutexLock lock(mutex_);
  for (Lane *lane : lanes_) lane->FileIsThere();
}

absl::Status RingServer::StartThread(std::span<const uint16_t> queues,
                                     size_t number, int cpu) {
  {
    absl::MutexLock lock(mutex_);
    ++starting_;
  }
  bedrock::Thread::Options options = {.name = absl::StrCat("fuse-", cpu),
                                      .affinity = OnlyCpu(cpu)};
  absl::StatusOr<bedrock::Thread> started = bedrock::Thread::Start(
      std::move(options),
      [this, queues, number, cpu] { Run(queues, number, cpu); });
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

void RingServer::Run(std::span<const uint16_t> queues, size_t number, int cpu) {
  auto lane = std::make_unique<Lane>(server_, messages_, number, cpu, mount_,
                                     own_file_);
  if (absl::Status opened = lane->Open(pool_); !opened.ok()) {
    Started(opened);
    return;
  }
  for (uint16_t queue : queues) lane->Add(queue);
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
  lane->AddFirstSlots(device_, payload_.bytes);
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
  bool ended = false;
  while (true) {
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

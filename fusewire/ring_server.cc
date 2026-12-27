// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/ring_server.h"

#include <sched.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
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
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/thread.h"
#include "fusewire/device_messages.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/pool.h"
#include "ringwork/ring.h"

namespace fusewire {
namespace {

// chosen: more operations than a thread has in flight at most times. Others
// wait their turn (co::Ring::Create).
constexpr unsigned kRingEntries = 256;

// A slot and the coroutine that serves it.
struct Served {
  Served(co::Io &io, const bedrock::FileDescriptor &device, uint16_t queue,
         size_t payload_size, RequestServer &server)
      : slot(device, queue, payload_size), request(io, slot.Serve(server)) {}

  RingSlot slot;
  // Last: its coroutine uses the slot.
  co::Request<absl::Status> request;
};

// The coroutine that reads the device.
struct Reader {
  Reader(co::Io &io, const bedrock::FileDescriptor &device, size_t payload_size,
         RequestServer &server)
      : request(io, ServeDevice(device, payload_size, server)) {}

  co::Request<absl::Status> request;
};

// What one thread serves with.
class Lane {
 public:
  // Makes the ring.
  absl::Status Open(co::ThreadPool &pool) {
    ABSL_ASSIGN_OR_RETURN(wake_, bedrock::syscalls::eventfd(0));
    blocking_.emplace(pool, inbox_);
    ABSL_ASSIGN_OR_RETURN(
        ring_, co::Ring::Create(kRingEntries, *blocking_, wake_,
                                [this] { inbox_.FinishAnswered(); }));
    return absl::OkStatus();
  }

  // Hands the kernel a slot for `queue`, with the next RunOnce.
  void Add(const bedrock::FileDescriptor &device, uint16_t queue,
           size_t payload_size, RequestServer &server) {
    slots_.push_back(
        std::make_unique<Served>(*ring_, device, queue, payload_size, server));
    slots_.back()->request.Start();
  }

  // Starts to read what the device says beside the ring.
  void ReadDevice(const bedrock::FileDescriptor &device, size_t payload_size,
                  RequestServer &server) {
    reader_.emplace(*ring_, device, payload_size, server);
    reader_->request.Start();
  }

  // Has the next RunOnce return, whatever else happens.
  void Wake() {
    bedrock::LogIfFailed(bedrock::syscalls::eventfd_write(wake_, 1),
                         "a wake of a ring's thread");
  }
  absl::Status RunOnce() { return ring_->RunOnce(); }

  // How those ended that have, of the slots and the reader of the device: the
  // first one's status that `counts`.
  absl::Status Ended(absl::FunctionRef<bool(const absl::Status &)> counts) {
    for (const std::unique_ptr<Served> &slot : slots_) {
      std::optional<absl::Status> &ended = slot->request.result();
      if (ended.has_value() && counts(*ended)) return *ended;
    }
    if (reader_.has_value()) {
      std::optional<absl::Status> &ended = reader_->request.result();
      if (ended.has_value() && counts(*ended)) return *ended;
    }
    return absl::OkStatus();
  }
  bool AllEnded() {
    if (reader_.has_value() && !reader_->request.result().has_value()) {
      return false;
    }
    return absl::c_all_of(slots_, [](const std::unique_ptr<Served> &slot) {
      return slot->request.result().has_value();
    });
  }

 private:
  bedrock::FileDescriptor wake_;
  // What other threads answered.
  co::Inbox inbox_{[this] { Wake(); }};
  // Set by Open.
  std::optional<co::PoolIo> blocking_;
  absl_nullable std::unique_ptr<co::Ring> ring_;
  std::vector<std::unique_ptr<Served>> slots_;
  std::optional<Reader> reader_;
};

// Whether `ended`, a slot's or the reader's, is something else than the
// connection's end.
bool IsFailure(const absl::Status &ended) {
  int error = bedrock::StatusToErrno(ended);
  return error != ENOTCONN && error != ECONNABORTED && error != ENODEV;
}

cpu_set_t Only(int cpu) {
  constexpr size_t kBits = std::numeric_limits<uint64_t>::digits;
  // What CPU_SET writes: -Wunsafe-buffer-usage refuses that macro.
  std::array<uint64_t, CPU_SETSIZE / kBits> words = {};
  auto bit = static_cast<size_t>(cpu);
  words.at(bit / kBits) = uint64_t{1} << (bit % kBits);
  return std::bit_cast<cpu_set_t>(words);
}

}  // namespace

absl::Status RingServer::Start(std::span<const RingThread> plan) {
  for (const RingThread &thread : plan) {
    bool reads_device = &thread == &plan.front();
    {
      absl::MutexLock lock(mutex_);
      ++starting_;
    }
    absl::StatusOr<bedrock::Thread> started = bedrock::Thread::Start(
        {.name = absl::StrCat("fuse-", thread.cpu),
         .affinity = Only(thread.cpu)},
        [this, thread, reads_device] { Run(thread, reads_device); });
    if (!started.ok()) {
      Started(started.status());
      break;
    }
    threads_.push_back(*std::move(started));
  }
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

void RingServer::Run(const RingThread &thread, bool reads_device) {
  auto lane = std::make_unique<Lane>();
  if (absl::Status opened = lane->Open(pool_); !opened.ok()) {
    Started(opened);
    return;
  }
  for (uint16_t queue : thread.queues) {
    lane->Add(device_, queue, payload_size_, server_);
  }
  // The kernel answers a registration that it refuses at once, and any other
  // only with a request. So this has the first RunOnce return when it has
  // handed all of them over.
  lane->Wake();
  absl::Status ran = lane->RunOnce();
  absl::Status started =
      ran.ok() ? lane->Ended([](const absl::Status &) { return true; }) : ran;
  Started(started);

  // Its end is no failure of the start, which is about the queues.
  if (started.ok() && reads_device) {
    lane->ReadDevice(device_, payload_size_, server_);
  }
  bool reported = !started.ok();
  while (true) {
    absl::Status failure = ran.ok() ? lane->Ended(&IsFailure) : ran;
    if (!failure.ok() && !std::exchange(reported, true)) on_failure_(failure);
    if (!ran.ok() || lane->AllEnded()) break;
    ran = lane->RunOnce();
  }
  // Without its ring the kernel may still write to the slots, so they stay.
  if (!ran.ok()) {
    bedrock::LogIfFailed(ran, "the memory of a thread's slots");
    absl::IgnoreLeak(lane.release());
  }
}

}  // namespace fusewire

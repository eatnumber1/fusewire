// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The threads, with real rings and no FUSE: /dev/null completes every command
// at once with 0 (drivers/char/mem.c:uring_cmd_null, Linux v6.18), which a slot
// takes for a request of zeros. A regular file refuses every command.
#include "fusewire/ring_server.h"

#include <fcntl.h>
#include <linux/fuse.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/thread.h"
#include "bedrock/whole_file.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_answer.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"
#include "fusewire/testonly/refuse_writes.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::Contains;
using ::testing::Le;
using ::testing::UnorderedElementsAreArray;

constexpr PayloadSize kPayloadSize = {.bytes = 8192, .exact = true};
// No file system has this st_dev.
constexpr dev_t kNoMount = 0;

// The CPUs that something happened on.
class CpuSet {
 public:
  void Record() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    cpus_.insert(sched_getcpu());
  }

  // Waits until it has `count` CPUs.
  absl::btree_set<int> WaitFor(size_t count)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return cpus_.size() >= count;
    };
    mutex_.Await(absl::Condition(&enough));
    return cpus_;
  }

 private:
  absl::Mutex mutex_;
  absl::btree_set<int> cpus_ ABSL_GUARDED_BY(mutex_);
};

// Records the CPU of each request, and replies with nothing.
class CpuRecorder final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &) override {
    served_.Record();
    co_return size_t{0};
  }
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  absl::btree_set<int> WaitFor(size_t count) { return served_.WaitFor(count); }

 private:
  CpuSet served_;
};

class RingServerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(pool_, bedrock::BlockingPool::Create("blocking"));
    ASSERT_OK_AND_ASSIGN(plan_, RingThreadsHere());
    std::string path = ::testing::TempDir() + "/file.XXXXXX";
    ASSERT_OK_AND_ASSIGN(file_, bedrock::syscalls::mkstemp(path));
  }

  absl_nullable std::unique_ptr<bedrock::BlockingPool> pool_;
  std::vector<RingThread> plan_;
  bedrock::FileDescriptor file_;
  CpuRecorder server_;
};

TEST_F(RingServerTest, EachThreadServesOnItsCpuAndReportsItsFailure) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::open("/dev/null", O_RDWR));
  absl::btree_set<int> cpus;
  for (const RingThread &thread : plan_) cpus.insert(thread.cpu);
  // chosen: one that has the queue's first slots, and more than one other.
  constexpr size_t kThreads = 3;
  plan_.front() = {.cpu = plan_.front().cpu,
                   .queues = {static_cast<uint16_t>(plan_.front().cpu)},
                   .threads = kThreads};
  absl::Mutex mutex;
  std::vector<int> failures;
  auto on_failure = [&](const absl::Status &status) {
    absl::MutexLock lock(mutex);
    failures.push_back(bedrock::StatusToErrno(status));
  };
  std::optional<RingServer> threads(std::in_place, device, kNoMount,
                                    kPayloadSize, server_, *pool_, on_failure);
  // A slot never waits here, so a thread may serve before it says it started.
  ASSERT_THAT(threads->Start(plan_), IsOk());
  EXPECT_EQ(server_.WaitFor(cpus.size()), cpus);
  // From here on every command fails, and not as when a connection ends.
  ASSERT_THAT(bedrock::syscalls::dup2(file_, device), IsOk());
  threads.reset();
  // Each thread also reads the messages, of which /dev/null has none, and that
  // has failed before.
  std::vector<int> expected(plan_.size(), EOPNOTSUPP);
  expected.insert(expected.end(), plan_.size() + kThreads - 1, EIO);
  EXPECT_THAT(failures, UnorderedElementsAreArray(expected));
}

// Has each request wait, and records the CPU of each that is cancelled.
class InterruptRecorder final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &) override {
    absl::Status waited = co_await go_on_.Wait();
    if (!waited.ok()) {
      cancelled_.Record();
      co_return waited;
    }
    co_return size_t{0};
  }
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  absl::btree_set<int> WaitForCancelled(size_t count) {
    return cancelled_.WaitFor(count);
  }
  void GoOn() { go_on_.Set(); }

 private:
  co::Event go_on_;
  CpuSet cancelled_;
};

TEST_F(RingServerTest, AnInterruptReachesEachThread) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::open("/dev/null", O_RDWR));
  absl::btree_set<int> cpus;
  for (const RingThread &thread : plan_) cpus.insert(thread.cpu);
  InterruptRecorder server;
  std::optional<RingServer> threads(std::in_place, device, kNoMount,
                                    kPayloadSize, server, *pool_,
                                    [](const absl::Status &) {});
  ASSERT_THAT(threads->Start(plan_), IsOk());
  // The number that every request of /dev/null has.
  threads->Interrupt(0);
  EXPECT_EQ(server.WaitForCancelled(cpus.size()), cpus);
  ASSERT_THAT(bedrock::syscalls::dup2(file_, device), IsOk());
  server.GoOn();
  threads.reset();
}

// Has each request wait, and counts them.
class Holder final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &) override
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    Count();
    absl::Status waited = co_await go_on_.Wait();
    if (!waited.ok()) co_return waited;
    co_return size_t{0};
  }
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  void WaitFor(size_t count) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return count_ >= count;
    };
    mutex_.Await(absl::Condition(&enough));
  }
  void GoOn() { go_on_.Set(); }

 private:
  void Count() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++count_;
  }

  co::Event go_on_;
  absl::Mutex mutex_;
  size_t count_ ABSL_GUARDED_BY(mutex_) = 0;
};

TEST_F(RingServerTest, AQueueGetsASlotWhenAllOfItsOwnServe) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::open("/dev/null", O_RDWR));
  size_t queues = 0;
  for (const RingThread &thread : plan_) queues += thread.queues.size();
  Holder server;
  std::optional<RingServer> threads(std::in_place, device, kNoMount,
                                    kPayloadSize, server, *pool_,
                                    [](const absl::Status &) {});
  ASSERT_THAT(threads->Start(plan_), IsOk());
  // chosen: a few more than it starts with.
  constexpr size_t kAdded = 8;
  server.WaitFor(queues * (kSlotsOfQueue + kAdded));
  ASSERT_THAT(bedrock::syscalls::dup2(file_, device), IsOk());
  server.GoOn();
  threads.reset();
}

// Answers each request at once, and records the slot that got it.
class SlotRecorder final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &slot) override
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    Record(slot);
    co_return size_t{0};
  }
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  // Waits for `count` requests, and returns how many slots got them.
  size_t WaitFor(size_t count) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return count_ >= count;
    };
    mutex_.Await(absl::Condition(&enough));
    return slots_.size();
  }

 private:
  void Record(const RingSlot &slot) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++count_;
    slots_.insert(&slot);
  }

  absl::Mutex mutex_;
  size_t count_ ABSL_GUARDED_BY(mutex_) = 0;
  absl::btree_set<const RingSlot *> slots_ ABSL_GUARDED_BY(mutex_);
};

// No proof tried: crux-llvm runs no coroutine and no kernel.
TEST_F(RingServerTest, AQueueWithAFreeSlotGetsNoOther) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::open("/dev/null", O_RDWR));
  size_t queues = 0;
  for (const RingThread &thread : plan_) queues += thread.queues.size();
  SlotRecorder server;
  std::optional<RingServer> threads(std::in_place, device, kNoMount,
                                    kPayloadSize, server, *pool_,
                                    [](const absl::Status &) {});
  ASSERT_THAT(threads->Start(plan_), IsOk());
  // chosen: each slot gets a few requests, one after the other.
  constexpr size_t kRequestsOfSlot = 10;
  EXPECT_THAT(server.WaitFor(queues * kSlotsOfQueue * kRequestsOfSlot),
              Le(queues * kSlotsOfQueue));
  ASSERT_THAT(bedrock::syscalls::dup2(file_, device), IsOk());
  threads.reset();
}

// Has its thread, at the first request, run on another CPU, as the kernel does
// when a thread's own goes offline. Says where it runs a good many later.
class MovingServer final : public RequestServer {
 public:
  explicit MovingServer(int elsewhere) : elsewhere_(elsewhere) {}

  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &) override
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    Count();
    co_return size_t{0};
  }
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  // Where it runs, or why it could not be moved.
  absl::StatusOr<int> Wait() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return count_ >= kEnough;
    };
    mutex_.Await(absl::Condition(&enough));
    if (!moved_.ok()) return moved_;
    return cpu_;
  }

 private:
  // chosen: several rounds of a thread with one queue.
  static constexpr size_t kEnough = 10 * kSlotsOfQueue;

  void Count() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    if (++count_ == 1) {
      moved_ = bedrock::syscalls::sched_setaffinity(0, OnlyCpu(elsewhere_));
    }
    if (count_ == kEnough) cpu_ = sched_getcpu();
  }

  const int elsewhere_;
  absl::Mutex mutex_;
  size_t count_ ABSL_GUARDED_BY(mutex_) = 0;
  absl::Status moved_ ABSL_GUARDED_BY(mutex_) = absl::OkStatus();
  int cpu_ ABSL_GUARDED_BY(mutex_) = -1;
};

// No proof tried: crux-llvm runs no coroutine and no kernel.
TEST_F(RingServerTest, AThreadThatWasMovedGoesBackToItsCpu) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::open("/dev/null", O_RDWR));
  MovingServer server(plan_.back().cpu);
  std::optional<RingServer> threads(std::in_place, device, kNoMount,
                                    kPayloadSize, server, *pool_,
                                    [](const absl::Status &) {});
  std::vector<RingThread> plan = {{.cpu = plan_.front().cpu, .queues = {0}}};
  ASSERT_THAT(threads->Start(plan), IsOk());
  EXPECT_THAT(server.Wait(), IsOkAndHolds(plan_.front().cpu));
  ASSERT_THAT(bedrock::syscalls::dup2(file_, device), IsOk());
  threads.reset();
}

// Has the next look of each ring at what wakes it fail.
absl::Status BreakRings() {
  ASSIGN_OR_RETURN(bedrock::FileDescriptor not_readable,
                   bedrock::syscalls::open("/dev/null", O_WRONLY));
  ASSIGN_OR_RETURN(std::vector<std::string> names,
                   bedrock::ListDirectory("/proc/self/fd"));
  for (const std::string &name : names) {
    absl::StatusOr<std::string> file =
        bedrock::syscalls::readlink(absl::StrCat("/proc/self/fd/", name));
    int number = -1;
    if (file.ok() && *file == "anon_inode:[eventfd]" &&
        absl::SimpleAtoi(name, &number)) {
      // The ring still waits for the file that the number had.
      ASSIGN_OR_RETURN(
          bedrock::FileDescriptor eventfd,
          bedrock::syscalls::dup(bedrock::BorrowedFd(number).get()));
      RETURN_IF_ERROR(bedrock::syscalls::dup2(not_readable, number));
      RETURN_IF_ERROR(bedrock::syscalls::eventfd_write(eventfd, 1));
    }
  }
  return absl::OkStatus();
}

// No proof tried: crux-llvm runs no coroutine and no kernel.
TEST_F(RingServerTest, AThreadWhoseRingFailsReportsItAndEnds) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::open("/dev/null", O_RDWR));
  absl::Mutex mutex;
  std::vector<int> failures;
  auto on_failure = [&](const absl::Status &status) {
    absl::MutexLock lock(mutex);
    failures.push_back(bedrock::StatusToErrno(status));
  };
  std::optional<RingServer> threads(std::in_place, device, kNoMount,
                                    kPayloadSize, server_, *pool_, on_failure);
  ASSERT_THAT(threads->Start(plan_), IsOk());
  ASSERT_THAT(BreakRings(), IsOk());
  threads.reset();
  EXPECT_THAT(failures, Contains(EBADF).Times(plan_.size()));
}

// Holds one request, once it is told to, and has it served after the forgets.
class RequestHolder final : public RequestServer {
 public:
  bool ForgetsFirst(const RingSlot &) const override {
    if (!hold_.exchange(false)) return false;
    held_.Notify();
    go_on_.WaitForNotification();
    return true;
  }
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &) override {
    co_return size_t{0};
  }
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  void HoldOne() {
    hold_ = true;
    held_.WaitForNotification();
  }
  void GoOn() { go_on_.Notify(); }

 private:
  mutable std::atomic<bool> hold_ = false;
  mutable absl::Notification held_;
  absl::Notification go_on_;
};

// A request that belongs on a ring is refused, and the kernel does not take the
// refusal. Its program would wait for ever, so the connection has to end, also
// when it is another request that reads the message.
// No proof: crux-llvm runs no thread and no kernel. None tried.
TEST_F(RingServerTest, ARefusalThatIsNotSentIsAFailure) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::open("/dev/null", O_RDWR));
  ASSERT_OK_AND_ASSIGN(
      auto sockets, bedrock::syscalls::socketpair(AF_UNIX, SOCK_SEQPACKET, 0));
  auto &[kernel, messages] = sockets;
  ASSERT_THAT(bedrock::syscalls::fcntl<F_SETFL>(messages, O_NONBLOCK), IsOk());
  // Without its body, so the decoder refuses it.
  fuse_in_header request = {};
  request.len = sizeof(request);
  request.opcode = FUSE_OPEN;
  request.unique = 2;
  auto bytes = std::bit_cast<std::array<char, sizeof(request)>>(request);
  ASSERT_THAT(bedrock::BackingWrite(kernel, bytes.data(), bytes.size()),
              IsOkAndHolds(bytes.size()));
  // What reads on after it fails, and does not wait.
  kernel = bedrock::FileDescriptor();

  absl::Mutex mutex;
  std::vector<int> failures;
  auto on_failure = [&](const absl::Status &status) {
    absl::MutexLock lock(mutex);
    failures.push_back(bedrock::StatusToErrno(status));
  };
  RequestHolder server;
  // The filter stays on the thread, and on those that the server starts.
  ASSERT_THAT(bedrock::Thread::Start(
                  {.name = "start"},
                  [&] {
                    ASSERT_THAT(RefuseWrites(ENOMEM), IsOk());
                    RingServer threads(device, kNoMount, kPayloadSize, server,
                                       *pool_, on_failure);
                    ASSERT_THAT(threads.Start(plan_), IsOk());
                    server.HoldOne();
                    ASSERT_THAT(bedrock::syscalls::dup2(messages, device),
                                IsOk());
                    server.GoOn();
                  }),
              IsOk());
  EXPECT_THAT(failures, Contains(ENOMEM));
}

TEST_F(RingServerTest, AStartThatTheKernelRefusesFails) {
  auto on_failure = [](const absl::Status &status) {
    ADD_FAILURE() << "Start says it: " << status;
  };
  RingServer threads(file_, kNoMount, kPayloadSize, server_, *pool_,
                     on_failure);
  EXPECT_THAT(bedrock::GetErrnoFromStatus(threads.Start(plan_)),
              IsOkAndHolds(EOPNOTSUPP));
}

TEST_F(RingServerTest, AThreadThatCannotStartFailsTheStart) {
  auto on_failure = [](const absl::Status &status) {
    ADD_FAILURE() << "Start says it: " << status;
  };
  RingServer threads(file_, kNoMount, kPayloadSize, server_, *pool_,
                     on_failure);
  // No machine that runs this has the last CPU that a mask can name.
  std::vector<RingThread> plan = {{.cpu = CPU_SETSIZE - 1, .queues = {0}}};
  EXPECT_THAT(bedrock::GetErrnoFromStatus(threads.Start(plan)),
              IsOkAndHolds(EINVAL));
}

}  // namespace
}  // namespace fusewire

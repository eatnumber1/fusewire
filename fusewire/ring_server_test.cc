// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The threads, with real rings and no FUSE: /dev/null completes every command
// at once with 0 (drivers/char/mem.c:uring_cmd_null, Linux v6.18), which a slot
// takes for a request of zeros. A regular file refuses every command.
#include "fusewire/ring_server.h"

#include <fcntl.h>
#include <sched.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_answer.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::ElementsAre;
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
  expected.insert(expected.end(), plan_.size(), EIO);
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

// Has each request wait, and says where the threads that got them may run.
class PlaceRecorder final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &) override
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    Record();
    absl::Status waited = co_await go_on_.Wait();
    if (!waited.ok()) co_return waited;
    co_return size_t{0};
  }
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  // Waits for `count` requests. For each thread the plan that it would make for
  // its own CPUs.
  std::vector<absl::StatusOr<std::vector<RingThread>>> WaitFor(size_t count)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return count_ >= count;
    };
    mutex_.Await(absl::Condition(&enough));
    std::vector<absl::StatusOr<std::vector<RingThread>>> places;
    places.reserve(places_.size());
    for (const auto &[thread, place] : places_) places.push_back(place);
    return places;
  }
  void GoOn() { go_on_.Set(); }

 private:
  void Record() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++count_;
    if (!places_.contains(std::this_thread::get_id())) {
      places_.emplace(std::this_thread::get_id(), RingThreadsHere());
    }
  }

  co::Event go_on_;
  absl::Mutex mutex_;
  size_t count_ ABSL_GUARDED_BY(mutex_) = 0;
  absl::btree_map<std::thread::id, absl::StatusOr<std::vector<RingThread>>>
      places_ ABSL_GUARDED_BY(mutex_);
};

// No proof tried: crux-llvm runs no coroutine and no kernel.
TEST_F(RingServerTest, OneThreadServesWhereItsCallerMayRun) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::open("/dev/null", O_RDWR));
  ASSERT_OK_AND_ASSIGN(int queues, PossibleCpus());
  PlaceRecorder server;
  std::optional<RingServer> threads(std::in_place, device, kNoMount,
                                    kPayloadSize, server, *pool_,
                                    [](const absl::Status &) {});
  ASSERT_THAT(threads->StartOne(static_cast<uint16_t>(queues)), IsOk());
  EXPECT_THAT(server.WaitFor(static_cast<size_t>(queues) * kSlotsOfQueue),
              ElementsAre(IsOkAndHolds(plan_)));
  ASSERT_THAT(bedrock::syscalls::dup2(file_, device), IsOk());
  server.GoOn();
  threads.reset();
}

// Answers each request at once, and says where the thread may run once it has
// had a good many.
class BoundRecorder final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &) override
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    Count();
    co_return size_t{0};
  }
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  absl::StatusOr<std::vector<RingThread>> Wait()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return count_ >= kEnough;
    };
    mutex_.Await(absl::Condition(&enough));
    return place_;
  }

 private:
  // chosen: several rounds of a thread with the queues of a few CPUs.
  static constexpr size_t kEnough = 10000;

  void Count() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    if (++count_ == kEnough) place_ = RingThreadsHere();
  }

  absl::Mutex mutex_;
  size_t count_ ABSL_GUARDED_BY(mutex_) = 0;
  // Once it has counted enough.
  absl::StatusOr<std::vector<RingThread>> place_ ABSL_GUARDED_BY(mutex_);
};

// /dev/null has a request for each queue in each round, so of one queue all
// come from CPU 0.
// No proof tried: crux-llvm runs no coroutine and no kernel.
TEST_F(RingServerTest, OneThreadRunsWhereAllItsRequestsComeFrom) {
  ASSERT_OK_AND_ASSIGN(int possible, PossibleCpus());
  std::vector<int> only_first = {0};
  bool may_run_there = plan_.front().cpu == 0;
  for (int queues : {1, possible}) {
    SCOPED_TRACE(queues);
    ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                         bedrock::syscalls::open("/dev/null", O_RDWR));
    BoundRecorder server;
    std::optional<RingServer> threads(std::in_place, device, kNoMount,
                                      kPayloadSize, server, *pool_,
                                      [](const absl::Status &) {});
    ASSERT_THAT(threads->StartOne(static_cast<uint16_t>(queues)), IsOk());
    EXPECT_THAT(server.Wait(),
                IsOkAndHolds(queues == 1 && may_run_there
                                 ? PlanRingThreads(possible, only_first)
                                 : plan_));
    ASSERT_THAT(bedrock::syscalls::dup2(file_, device), IsOk());
    threads.reset();
  }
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

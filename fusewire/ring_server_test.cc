// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The threads, with real rings and no FUSE: /dev/null completes every command
// at once with 0 (drivers/char/mem.c:uring_cmd_null, Linux v6.18), which a slot
// takes for a request of zeros. A regular file refuses every command.
#include "fusewire/ring_server.h"

#include <fcntl.h>
#include <linux/fuse.h>
#include <sched.h>
#include <sys/resource.h>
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
#include "absl/cleanup/cleanup.h"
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
using ::absl_testing::StatusIs;
using ::testing::_;
using ::testing::AnyOf;
using ::testing::Contains;
using ::testing::Each;
using ::testing::Ge;
using ::testing::HasSubstr;
using ::testing::Le;
using ::testing::SizeIs;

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
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest &) override {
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

// For a test whose failures another one checks.
void IgnoreFailure(const absl::Status & /*failure*/) {}

class RingServerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(pool_, bedrock::BlockingPool::Create("blocking"));
    ASSERT_OK_AND_ASSIGN(plan_, RingThreadsHere());
    // A test that needs more says so. All of them, on a machine with many CPUs,
    // are more than the limits of a run let it have: RLIMIT_DATA counts their
    // stacks, and some kernels count the rings of all runs at once against
    // RLIMIT_MEMLOCK.
    for (RingThread &thread : plan_) thread.threads = 1;
    std::string path = ::testing::TempDir() + "/file.XXXXXX";
    ASSERT_OK_AND_ASSIGN(file_, bedrock::syscalls::mkstemp(path));
  }

  // Has every command on `device`, which was /dev/null, fail from here on, and
  // so the threads end, which a RingServer waits for. That is not how the end
  // of a connection fails them. Each test does it however it ends.
  void End(const bedrock::FileDescriptor &device) const {
    EXPECT_THAT(bedrock::syscalls::dup2(file_, device), IsOk());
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
  absl::Cleanup end = [&] { End(device); };
  // A slot never waits here, so a thread may serve before it says it started.
  ASSERT_THAT(threads->Start(plan_), IsOk());
  EXPECT_EQ(server_.WaitFor(cpus.size()), cpus);
  std::move(end).Invoke();
  threads.reset();
  // Each thread also reads the messages, of which /dev/null has none, and that
  // has failed before.
  size_t count = 0;
  for (const RingThread &thread : plan_) count += thread.threads;
  EXPECT_THAT(failures, Contains(EIO).Times(count));
  // Of the threads of a queue, those that sent a reply after that.
  EXPECT_THAT(failures, Contains(EOPNOTSUPP).Times(Ge(plan_.size())));
  EXPECT_THAT(failures, SizeIs(Le(2 * count)));
  EXPECT_THAT(failures, Each(AnyOf(EIO, EOPNOTSUPP)));
}

// Has each request wait, and records the CPU of each that is cancelled.
class InterruptRecorder final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest &) override {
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
  RingServer threads(device, kNoMount, kPayloadSize, server, *pool_,
                     IgnoreFailure);
  absl::Cleanup end = [&] {
    End(device);
    server.GoOn();
  };
  ASSERT_THAT(threads.Start(plan_), IsOk());
  // The number that every request of /dev/null has.
  threads.Interrupt(0);
  EXPECT_EQ(server.WaitForCancelled(cpus.size()), cpus);
}

// Blocks each thread at the first request that it starts. Has every other wait,
// and counts those that were cancelled before they began.
class LastRuns final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest &) override
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    if (BlocksThread()) co_return size_t{0};
    absl::Status waited = co_await go_on_.Wait();
    if (!waited.ok()) {
      CountCancelled();
      co_return waited;
    }
    co_return size_t{0};
  }
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  // Each thread asks this before it looks for requests. All but the first wait
  // until that one is blocked, and so has listed what it got: they would end if
  // they found nothing, as they can't read the messages.
  bool zero_copy() const override ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto listed = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return !threads_.empty();
    };
    pid_t thread = bedrock::syscalls::gettid();
    if (!first_.has_value()) first_ = thread;
    if (first_ != thread) mutex_.Await(absl::Condition(&listed));
    return false;
  }

  // Waits until `threads` threads are blocked, and no other will be.
  void WaitForThreads(size_t threads) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto all = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return threads_.size() == threads;
    };
    mutex_.Await(absl::Condition(&all));
  }
  // Lets the last of those go on alone, and waits until it has begun `count`
  // requests. How many of them were cancelled by then.
  size_t RunLast(size_t count) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    last_runs_ = true;
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return begun_ >= count;
    };
    mutex_.Await(absl::Condition(&enough));
    return cancelled_;
  }
  void GoOn() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    go_on_.Set();
    absl::MutexLock lock(mutex_);
    all_run_ = true;
  }

 private:
  // Blocks the thread if it is its first time here, and says whether it was.
  bool BlocksThread() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    if (!threads_.insert(bedrock::syscalls::gettid()).second) {
      ++begun_;
      return false;
    }
    size_t number = threads_.size();
    auto runs = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return all_run_ || (last_runs_ && number == threads_.size());
    };
    mutex_.Await(absl::Condition(&runs));
    return true;
  }
  void CountCancelled() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++cancelled_;
  }

  co::Event go_on_;
  mutable absl::Mutex mutex_;
  mutable std::optional<pid_t> first_ ABSL_GUARDED_BY(mutex_);
  absl::btree_set<pid_t> threads_ ABSL_GUARDED_BY(mutex_);
  bool last_runs_ ABSL_GUARDED_BY(mutex_) = false;
  bool all_run_ ABSL_GUARDED_BY(mutex_) = false;
  size_t begun_ ABSL_GUARDED_BY(mutex_) = 0;
  size_t cancelled_ ABSL_GUARDED_BY(mutex_) = 0;
};

// The first thread gets all requests, and the others take theirs from the list.
// No proof tried: crux-llvm runs no second thread. formal/cpu_ring.tla has the
// step, and "interrupt only what has started" is the mistake.
TEST_F(RingServerTest, AnInterruptGoesWithTheRequestToAnotherThread) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::open("/dev/null", O_RDWR));
  plan_.resize(1);
  // chosen: the one that the interrupt finds, one more that blocks, and the one
  // that goes on.
  constexpr size_t kThreads = 3;
  plan_.front() = {.cpu = plan_.front().cpu,
                   .queues = {static_cast<uint16_t>(plan_.front().cpu)},
                   .threads = kThreads};
  LastRuns server;
  RingServer threads(device, kNoMount, kPayloadSize, server, *pool_,
                     IgnoreFailure);
  absl::Cleanup end = [&] {
    End(device);
    server.GoOn();
  };
  ASSERT_THAT(threads.Start(plan_), IsOk());
  server.WaitForThreads(kThreads);
  // The number that every request of /dev/null has. The first thread can't look
  // for it now.
  threads.Interrupt(0);
  constexpr size_t kListed = kSlotsOfQueue - kThreads;
  // One more has begun, so that the last of those has ended or waits.
  EXPECT_THAT(server.RunLast(kListed + 1), Ge(kListed));
}

// Has each request wait, and counts them.
class Holder final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest &) override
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
  RingServer threads(device, kNoMount, kPayloadSize, server, *pool_,
                     IgnoreFailure);
  absl::Cleanup end = [&] {
    End(device);
    server.GoOn();
  };
  ASSERT_THAT(threads.Start(plan_), IsOk());
  // chosen: a few more than it starts with.
  constexpr size_t kAdded = 8;
  server.WaitFor(queues * (kSlotsOfQueue + kAdded));
}

// Answers each request at once, and records the slot that got it.
class SlotRecorder final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest &slot) override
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
  void Record(const SlotRequest &slot) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++count_;
    slots_.insert(&slot);
  }

  absl::Mutex mutex_;
  size_t count_ ABSL_GUARDED_BY(mutex_) = 0;
  absl::btree_set<const SlotRequest *> slots_ ABSL_GUARDED_BY(mutex_);
};

// No proof tried: crux-llvm runs no coroutine and no kernel.
TEST_F(RingServerTest, AQueueWithAFreeSlotGetsNoOther) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::open("/dev/null", O_RDWR));
  size_t queues = 0;
  for (const RingThread &thread : plan_) queues += thread.queues.size();
  SlotRecorder server;
  RingServer threads(device, kNoMount, kPayloadSize, server, *pool_,
                     IgnoreFailure);
  absl::Cleanup end = [&] { End(device); };
  ASSERT_THAT(threads.Start(plan_), IsOk());
  // chosen: each slot gets a few requests, one after the other.
  constexpr size_t kRequestsOfSlot = 10;
  EXPECT_THAT(server.WaitFor(queues * kSlotsOfQueue * kRequestsOfSlot),
              Le(queues * kSlotsOfQueue));
}

// Has its thread, at the first request, run on another CPU, as the kernel does
// when a thread's own goes offline. Says where it runs a good many later.
class MovingServer final : public RequestServer {
 public:
  explicit MovingServer(int elsewhere) : elsewhere_(elsewhere) {}

  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest &) override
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
  RingServer threads(device, kNoMount, kPayloadSize, server, *pool_,
                     IgnoreFailure);
  absl::Cleanup end = [&] { End(device); };
  std::vector<RingThread> plan = {{.cpu = plan_.front().cpu, .queues = {0}}};
  ASSERT_THAT(threads.Start(plan), IsOk());
  EXPECT_THAT(server.Wait(), IsOkAndHolds(plan_.front().cpu));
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
  absl::Cleanup end = [&] { End(device); };
  ASSERT_THAT(threads->Start(plan_), IsOk());
  ASSERT_THAT(BreakRings(), IsOk());
  std::move(end).Cancel();
  threads.reset();
  EXPECT_THAT(failures, Contains(EBADF).Times(plan_.size()));
}

// Holds one request, once it is told to, and has it served after the forgets.
class RequestHolder final : public RequestServer {
 public:
  bool ForgetsFirst(const SlotRequest &) const override {
    if (!hold_.exchange(false)) return false;
    held_.Notify();
    go_on_.WaitForNotification();
    return true;
  }
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest &) override {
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

// A server that asks for requests in the order of the kernel.
class InOrder final : public RequestServer {
 public:
  bool wants_order() const override { return true; }
  co::Co<absl::Status> Forget(
      std::span<const dcfs::ForgetOne> /*forgets*/) override {
    co_return absl::OkStatus();
  }
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest & /*slot*/) override {
    co_return size_t{0};
  }
};

// No proof tried: crux-llvm runs no thread, which Start needs.
TEST_F(RingServerTest, AnOrderNeedsOneThread) {
  InOrder server;
  auto on_failure = [](const absl::Status &status) {
    ADD_FAILURE() << "Start says it: " << status;
  };
  RingServer threads(file_, kNoMount, kPayloadSize, server, *pool_, on_failure);
  RingThread two = plan_.front();
  two.threads = 2;
  EXPECT_THAT(threads.Start({&two, 1}),
              StatusIs(absl::StatusCode::kInvalidArgument));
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

// No proof tried: crux-llvm runs no kernel.
TEST_F(RingServerTest, AThreadThatCannotOpenItsRingFailsTheStart) {
  auto on_failure = [](const absl::Status &status) {
    ADD_FAILURE() << "Start says it: " << status;
  };
  RingServer threads(file_, kNoMount, kPayloadSize, server_, *pool_,
                     on_failure);
  ASSERT_OK_AND_ASSIGN(rlimit files,
                       bedrock::syscalls::getrlimit(RLIMIT_NOFILE));
  // The least with which there can be one file more: RingServer::Open has it,
  // and a thread none.
  rlimit one = {.rlim_cur = 0, .rlim_max = files.rlim_max};
  do {
    ++one.rlim_cur;
    ASSERT_THAT(bedrock::syscalls::setrlimit(RLIMIT_NOFILE, one), IsOk());
  } while (!bedrock::syscalls::eventfd(0).ok());
  absl::Status started = threads.Start(plan_);
  ASSERT_THAT(bedrock::syscalls::setrlimit(RLIMIT_NOFILE, files), IsOk());
  EXPECT_THAT(bedrock::GetErrnoFromStatus(started), IsOkAndHolds(EMFILE));
}

// The kernel says only that it has no memory. Which kernels say so for the
// limit is in DESIGN.md, so a filter says it here. No proof tried: crux-llvm
// runs no kernel.
TEST_F(RingServerTest, AStartWithoutMemoryForARingNamesTheLimit) {
  // The filter stays on the thread, and on those that the server starts.
  ASSERT_THAT(bedrock::Thread::Start(
                  {.name = "start"},
                  [this] {
                    ASSERT_THAT(RefuseRings(ENOMEM), IsOk());
                    RingServer threads(file_, kNoMount, kPayloadSize, server_,
                                       *pool_, IgnoreFailure);
                    absl::Status started = threads.Start(plan_);
                    EXPECT_THAT(bedrock::GetErrnoFromStatus(started),
                                IsOkAndHolds(ENOMEM));
                    EXPECT_THAT(started,
                                StatusIs(_, HasSubstr("RLIMIT_MEMLOCK")));
                  }),
              IsOk());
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

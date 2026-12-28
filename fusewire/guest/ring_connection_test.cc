// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A connection of the kernel that a RingServer serves, from its INIT to its
// end: what the tests beside the code can only show each half of.
// include-cleaner attributes sigset_t to this header, and SIG_BLOCK to
// <signal.h>, not <csignal>.
#include <bits/types/sigset_t.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <sched.h>
// NOLINTNEXTLINE(modernize-deprecated-headers): the declarations' header.
#include <signal.h>
#include <sys/poll.h>
#include <sys/stat.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/blocking_counter.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "bedrock/thread.h"
#include "fusewire/connection.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/guest/ring_mount.h"
#include "fusewire/init_choice.h"
#include "fusewire/kernel_ring.h"
#include "fusewire/notices.h"
#include "fusewire/ring_server.h"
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
using ::testing::AnyOf;
using ::testing::Each;
using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::SizeIs;

// The files of the mount, by node. A stat of the second one waits until its
// request is cancelled. The kernel keeps the name and attributes of the third.
constexpr uint64_t kFile = 2;
constexpr uint64_t kStuck = 3;
constexpr uint64_t kKept = 4;
constexpr std::string_view kFileName = "file";
constexpr std::string_view kStuckName = "stuck";
constexpr std::string_view kKeptName = "kept";
// chosen: longer than the test, in seconds.
constexpr uint64_t kKeptFor = 3600;
// What the names start with whose lookup waits so. There is no such file.
constexpr std::string_view kStuckLookup = "lookup";
// A name whose lookup blocks its ring thread, which a server must not do.
constexpr std::string_view kBlockName = "block";

// Answers a stat of the files, and a poll of the first. The kernel may keep
// nothing of the first two.
class ThreeFiles final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &slot) override
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    Record(slot.header());
    if (slot.header().opcode == FUSE_LOOKUP) {
      // The name ends in a NUL.
      std::string_view name = slot.payload().data();
      if (name.starts_with(kStuckLookup)) {
        CountStuckLookup();
        co_return (co_await never_.Wait());
      }
      if (name == kBlockName) BlockThread();
      uint64_t node = NodeOf(name);
      if (node == 0) co_return bedrock::ErrnoToStatus(ENOENT, name);
      fuse_entry_out entry = {};
      entry.nodeid = node;
      entry.entry_valid = node == kKept ? kKeptFor : 0;
      entry.attr_valid = entry.entry_valid;
      entry.attr.ino = entry.nodeid;
      entry.attr.mode = S_IFREG;
      CountLookup();
      bedrock::Store(slot.reply_payload(), entry);
      co_return sizeof(entry);
    }
    if (slot.header().opcode == FUSE_POLL) {
      fuse_poll_out poll = {};
      poll.revents = EventsFor(bedrock::Load<fuse_poll_in>(slot.op_header()));
      bedrock::Store(slot.reply_payload(), poll);
      co_return sizeof(poll);
    }
    if (slot.header().opcode != FUSE_GETATTR) {
      co_return bedrock::ErrnoToStatus(ENOSYS, "stat and poll are served");
    }
    uint64_t node = slot.header().nodeid;
    if (node == kStuck) {
      absl::Status waited = co_await never_.Wait();
      if (!waited.ok()) co_return waited;
    }
    bedrock::Store(slot.reply_payload(), AttributesOf(node));
    co_return sizeof(fuse_attr_out);
  }

  void Forget(std::span<const dcfs::ForgetOne> forgets) override
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    for (const dcfs::ForgetOne &each : forgets) lookups_ -= each.nlookup;
  }

  bool ForgetsFirst() const override { return true; }

  // Waits until a lookup blocks its thread.
  void WaitUntilBlocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    mutex_.Await(absl::Condition(&blocked_));
  }
  void Unblock() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    blocked_ = false;
  }

  // The CPU that each request since the last call was served on.
  std::vector<int> TakeCpus() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return std::exchange(cpus_, {});
  }
  void WaitUntilStuckStats(int count) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return stuck_stats_ == count;
    };
    mutex_.Await(absl::Condition(&enough));
  }
  void WaitUntilStuckLookups(int count) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return stuck_lookups_ == count;
    };
    mutex_.Await(absl::Condition(&enough));
  }
  // Waits for a poll by a program that waits, and gives the kernel's handle of
  // the open file.
  uint64_t WaitUntilPolled() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    mutex_.Await(absl::Condition(&polled_));
    return poll_handle_;
  }
  // Has the first file be readable.
  void MakeReadable() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    readable_ = true;
  }
  // How many lookups the kernel has not forgotten.
  uint64_t lookups() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return lookups_;
  }
  void WaitUntilForgotten() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto none = [this]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return lookups_ == 0;
    };
    mutex_.Await(absl::Condition(&none));
  }

 private:
  // The file of that name, or 0.
  static uint64_t NodeOf(std::string_view name) {
    if (name == kFileName) return kFile;
    if (name == kStuckName) return kStuck;
    return name == kKeptName ? kKept : 0;
  }
  static fuse_attr_out AttributesOf(uint64_t node) {
    fuse_attr_out attr = {};
    attr.attr_valid = node == kKept ? kKeptFor : 0;
    attr.attr.ino = node;
    attr.attr.mode = node == FUSE_ROOT_ID ? S_IFDIR : S_IFREG;
    return attr;
  }
  void Record(const fuse_in_header &header)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    cpus_.push_back(sched_getcpu());
    if (header.opcode == FUSE_GETATTR && header.nodeid == kStuck) {
      ++stuck_stats_;
    }
  }
  uint32_t EventsFor(const fuse_poll_in &poll)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    if ((poll.flags & FUSE_POLL_SCHEDULE_NOTIFY) != 0) {
      polled_ = true;
      poll_handle_ = poll.kh;
    }
    return readable_ ? POLLIN : 0;
  }
  void BlockThread() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    blocked_ = true;
    auto unblocked = [this]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return !blocked_;
    };
    mutex_.Await(absl::Condition(&unblocked));
  }
  void CountLookup() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++lookups_;
  }

  void CountStuckLookup() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++stuck_lookups_;
  }

  co::Event never_;
  absl::Mutex mutex_;
  std::vector<int> cpus_ ABSL_GUARDED_BY(mutex_);
  uint64_t lookups_ ABSL_GUARDED_BY(mutex_) = 0;
  int stuck_stats_ ABSL_GUARDED_BY(mutex_) = 0;
  bool blocked_ ABSL_GUARDED_BY(mutex_) = false;
  int stuck_lookups_ ABSL_GUARDED_BY(mutex_) = 0;
  bool polled_ ABSL_GUARDED_BY(mutex_) = false;
  uint64_t poll_handle_ ABSL_GUARDED_BY(mutex_) = 0;
  bool readable_ ABSL_GUARDED_BY(mutex_) = false;
};

// The errno of a stat of `path`, or 0.
int StatErrno(const std::string &path) {
  absl::StatusOr<struct stat> found = bedrock::syscalls::stat(path);
  return found.ok() ? 0 : bedrock::StatusToErrno(found.status());
}

// Lets the programs of one CPU go on together, all of them before the ring
// thread of that CPU, which has no real-time priority (sched(7)).
class Gate {
 public:
  explicit Gate(int programs) : arriving_(programs) {}

  // Waits for Open. Called by each of the programs.
  void Wait() {
    SetPriority(1);
    arriving_.DecrementCount();
    open_.WaitForNotification();
  }
  // Waits until all have come, and lets them go on `cpu`, which is theirs.
  absl::Status Open(const cpu_set_t &cpu) {
    arriving_.Wait();
    // It keeps the CPU until it has woken all of them.
    return bedrock::Thread::Start({.name = "gate", .affinity = cpu},
                                  [this] {
                                    SetPriority(2);
                                    open_.Notify();
                                  })
        .status();
  }

 private:
  static void SetPriority(int priority) {
    bedrock::LogIfFailed(
        bedrock::syscalls::sched_setscheduler(0, SCHED_FIFO, priority),
        "a real-time priority");
  }

  absl::BlockingCounter arriving_;
  absl::Notification open_;
};

// A program that calls stat once, on a thread of its own.
class StatProgram {
 public:
  // With a `gate`, which outlives this, it waits there before it calls stat.
  explicit StatProgram(std::string path, Gate *absl_nullable gate = nullptr)
      : path_(std::move(path)), gate_(gate) {}

  // Starts it, on `cpus`, with the signals `unblocked` let through.
  absl::Status Start(const sigset_t &unblocked,
                     std::optional<cpu_set_t> cpus = std::nullopt) {
    unblocked_ = unblocked;
    ASSIGN_OR_RETURN(
        bedrock::Thread thread,
        bedrock::Thread::Start({.name = "program", .affinity = cpus},
                               [this] { Run(); }));
    thread_.emplace(std::move(thread));
    return absl::OkStatus();
  }
  // Waits for its end, and gives its errno, or 0.
  int Errno() {
    thread_.reset();
    return errno_;
  }

 private:
  void Run() {
    if (gate_ != nullptr) gate_->Wait();
    bedrock::LogIfFailed(
        bedrock::syscalls::pthread_sigmask(SIG_UNBLOCK, unblocked_),
        "the program's signal mask");
    errno_ = StatErrno(path_);
  }

  const std::string path_;
  Gate *const absl_nullable gate_;
  sigset_t unblocked_ = {};
  int errno_ = -1;
  // Last: it uses the members above.
  std::optional<bedrock::Thread> thread_;
};

// A program that polls `file`, which outlives it, until that can be read, on a
// thread of its own.
class PollProgram {
 public:
  explicit PollProgram(const bedrock::FileDescriptor &file) : file_(file) {}

  absl::Status Start() {
    ASSIGN_OR_RETURN(bedrock::Thread thread,
                     bedrock::Thread::Start({.name = "program"}, [this] {
                       events_ = bedrock::syscalls::poll(file_, POLLIN,
                                                         /*timeout_ms=*/-1);
                     }));
    thread_.emplace(std::move(thread));
    return absl::OkStatus();
  }
  // Waits for its end, and gives what poll said.
  absl::StatusOr<int16_t> Events() {
    thread_.reset();
    return events_;
  }

 private:
  const bedrock::FileDescriptor &file_;
  absl::StatusOr<int16_t> events_ = 0;
  // Last: it uses the members above.
  std::optional<bedrock::Thread> thread_;
};

absl::StatusOr<dcfs::InitChoice> GrantNothingMore(
    const dcfs::InitOffer &offer) {
  return dcfs::InitChoice{.grants = dcfs::InitGrants(offer), .limits = {}};
}

class RingConnectionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // On every thread but the one that a test sends it to.
    sigemptyset(&signal_);
    sigaddset(&signal_, SIGUSR1);
    ASSERT_THAT(bedrock::syscalls::pthread_sigmask(SIG_BLOCK, signal_), IsOk());
    ASSERT_OK_AND_ASSIGN(device_, OpenDevice());
    ASSERT_THAT(bedrock::WriteStringToFile(kKernelRingSwitch, "1"), IsOk());
    ASSERT_THAT(RequireKernelRing(), IsOk());
    ASSERT_OK_AND_ASSIGN(mountpoint_, Mount(device_));
    ASSERT_OK_AND_ASSIGN(pool_, bedrock::BlockingPool::Create("blocking"));
    ASSERT_OK_AND_ASSIGN(plan_, RingThreadsHere());
    ASSERT_OK_AND_ASSIGN(stop_, bedrock::syscalls::eventfd(0));
    ASSERT_OK_AND_ASSIGN(
        connection_, Connection::Start(device_, mountpoint_, &GrantNothingMore,
                                       files_, *pool_));
  }

  void TearDown() override {
    // No ring thread has failed, up to its end.
    if (connection_ != nullptr) EXPECT_THAT(Stop(), IsOk());
    connection_.reset();
    if (!mountpoint_.empty()) {
      EXPECT_THAT(bedrock::BackingUmount2(mountpoint_, MNT_DETACH), IsOk());
    }
  }

  // Has the connection end, as a daemon's signal does.
  absl::Status Stop() {
    RETURN_IF_ERROR(bedrock::syscalls::eventfd_write(stop_, 1));
    return connection_->Serve(stop_);
  }

  std::string Path(std::string_view name) const {
    return absl::StrCat(mountpoint_, "/", name);
  }

  sigset_t signal_ = {};
  std::string mountpoint_;
  bedrock::FileDescriptor device_;
  bedrock::FileDescriptor stop_;
  ThreeFiles files_;
  absl_nullable std::unique_ptr<bedrock::BlockingPool> pool_;
  std::vector<RingThread> plan_;
  absl_nullable std::unique_ptr<Connection> connection_;
};

TEST_F(RingConnectionTest, ARequestIsServedOnTheCpuOfItsProgram) {
  ASSERT_GT(plan_.size(), 1);
  for (const RingThread &thread : plan_) {
    files_.TakeCpus();
    StatProgram program(Path(kFileName));
    ASSERT_THAT(program.Start(signal_, OnlyCpu(thread.cpu)), IsOk());
    EXPECT_EQ(program.Errno(), 0);
    std::vector<int> cpus = files_.TakeCpus();
    EXPECT_THAT(cpus, Not(IsEmpty()));
    EXPECT_THAT(cpus, Each(Eq(thread.cpu)));
  }
}

TEST_F(RingConnectionTest, LookupsInOneDirectoryRunAtTheSameTime) {
  ASSERT_GT(plan_.size(), 1);
  StatProgram first(Path(absl::StrCat(kStuckLookup, 1)));
  ASSERT_THAT(first.Start(signal_, OnlyCpu(plan_[0].cpu)), IsOk());
  StatProgram second(Path(absl::StrCat(kStuckLookup, 2)));
  ASSERT_THAT(second.Start(signal_, OnlyCpu(plan_[1].cpu)), IsOk());
  files_.WaitUntilStuckLookups(2);
  ASSERT_THAT(Stop(), IsOk());
  EXPECT_EQ(first.Errno(), ECONNABORTED);
  EXPECT_EQ(second.Errno(), ECONNABORTED);
}

TEST_F(RingConnectionTest, ABurstOfRequestsThatWaitDoesNotHoldUpItsCpu) {
  cpu_set_t cpu = OnlyCpu(plan_.front().cpu);
  // chosen: more than a slot or two could take.
  constexpr int kBurst = 6;
  Gate gate(kBurst);
  std::vector<std::unique_ptr<StatProgram>> waiting;
  for (int i = 1; i <= kBurst; ++i) {
    waiting.push_back(std::make_unique<StatProgram>(
        Path(absl::StrCat(kStuckLookup, i)), &gate));
    ASSERT_THAT(waiting.back()->Start(signal_, cpu), IsOk());
  }
  ASSERT_THAT(gate.Open(cpu), IsOk());
  files_.WaitUntilStuckLookups(kBurst);
  StatProgram program(Path(kFileName));
  ASSERT_THAT(program.Start(signal_, cpu), IsOk());
  EXPECT_EQ(program.Errno(), 0);
  ASSERT_THAT(Stop(), IsOk());
  for (const std::unique_ptr<StatProgram> &each : waiting) {
    EXPECT_EQ(each->Errno(), ECONNABORTED);
  }
}

TEST_F(RingConnectionTest, ARequestIsServedHoweverManyOfItsCpuWait) {
  cpu_set_t cpu = OnlyCpu(plan_.front().cpu);
  // chosen: a few more than the slots that it starts with.
  constexpr int kBurst = static_cast<int>(kSlotsOfQueue) + 8;
  Gate gate(kBurst);
  std::vector<std::unique_ptr<StatProgram>> waiting;
  for (int i = 0; i < kBurst; ++i) {
    waiting.push_back(std::make_unique<StatProgram>(Path(kStuckName), &gate));
    ASSERT_THAT(waiting.back()->Start(signal_, cpu), IsOk());
  }
  ASSERT_THAT(gate.Open(cpu), IsOk());
  files_.WaitUntilStuckStats(kBurst);
  StatProgram program(Path(kFileName));
  ASSERT_THAT(program.Start(signal_, cpu), IsOk());
  EXPECT_EQ(program.Errno(), 0);
  ASSERT_THAT(Stop(), IsOk());
  for (const std::unique_ptr<StatProgram> &each : waiting) {
    EXPECT_EQ(each->Errno(), ECONNABORTED);
  }
}

TEST_F(RingConnectionTest, DroppedAttributesAreAskedForAgain) {
  std::string path = absl::StrCat(mountpoint_, "/", kKeptName);
  EXPECT_EQ(StatErrno(path), 0);
  files_.TakeCpus();
  EXPECT_EQ(StatErrno(path), 0);
  EXPECT_THAT(files_.TakeCpus(), IsEmpty());

  EXPECT_THAT(DropAttributes(device_, kKept), IsOk());
  EXPECT_EQ(StatErrno(path), 0);
  EXPECT_THAT(files_.TakeCpus(), SizeIs(1));

  // The kernel never looked this one up.
  EXPECT_THAT(DropAttributes(device_, kFile), IsOk());
  bedrock::FileDescriptor none;
  EXPECT_THAT(bedrock::GetErrnoFromStatus(DropAttributes(none, kKept)),
              IsOkAndHolds(EBADF));
}

// Not a proof, because the kernel is what waits and wakes. //proofs has what
// POLL's request, answer and wakeup say.
TEST_F(RingConnectionTest, AProgramThatPollsWaitsUntilItIsWoken) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor file,
                       bedrock::syscalls::open(Path(kFileName), O_RDONLY));
  EXPECT_THAT(bedrock::syscalls::poll(file, POLLIN, /*timeout_ms=*/0),
              IsOkAndHolds(0));
  PollProgram program(file);
  ASSERT_THAT(program.Start(), IsOk());
  uint64_t handle = files_.WaitUntilPolled();
  files_.MakeReadable();
  EXPECT_THAT(WakePollers(device_, handle), IsOk());
  EXPECT_THAT(program.Events(), IsOkAndHolds(POLLIN));

  // Of no open file.
  EXPECT_THAT(WakePollers(device_, handle + 1), IsOk());
  bedrock::FileDescriptor none;
  EXPECT_THAT(bedrock::GetErrnoFromStatus(WakePollers(none, handle)),
              IsOkAndHolds(EBADF));
}

TEST_F(RingConnectionTest, EachLookupIsForgotten) {
  // chosen: a few lookups of one name, whose number the kernel sends in one.
  constexpr int kStats = 5;
  for (int i = 0; i < kStats; ++i) {
    ASSERT_EQ(StatErrno(Path(kFileName)), 0);
  }
  EXPECT_EQ(files_.lookups(), kStats);
  // The names and inodes that nothing uses (proc_sys_vm(5)).
  ASSERT_THAT(bedrock::WriteStringToFile("/proc/sys/vm/drop_caches", "2"),
              IsOk());
  files_.WaitUntilForgotten();
}

TEST_F(RingConnectionTest, ARequestIsServedAfterTheForgetsBeforeIt) {
  ASSERT_GT(plan_.size(), 1);
  ASSERT_EQ(StatErrno(Path(kFileName)), 0);
  ASSERT_EQ(files_.lookups(), 1);
  // The first thread reads the device, and now cannot.
  StatProgram blocks(Path(kBlockName));
  ASSERT_THAT(blocks.Start(signal_, OnlyCpu(plan_[0].cpu)), IsOk());
  files_.WaitUntilBlocked();
  // The names and inodes that nothing uses (proc_sys_vm(5)).
  ASSERT_THAT(bedrock::WriteStringToFile("/proc/sys/vm/drop_caches", "2"),
              IsOk());
  // chosen: a name that is not there, so that the kernel keeps nothing of it.
  StatProgram program(Path("other"));
  ASSERT_THAT(program.Start(signal_, OnlyCpu(plan_[1].cpu)), IsOk());
  EXPECT_EQ(program.Errno(), ENOENT);
  EXPECT_EQ(files_.lookups(), 0);
  files_.Unblock();
  EXPECT_EQ(blocks.Errno(), ENOENT);
}

TEST_F(RingConnectionTest, ASignalCancelsTheRequestOfItsProgram) {
  // Not SIG_DFL, which ends the process.
  ASSERT_THAT(bedrock::syscalls::sigaction(SIGUSR1, [](int) {}), IsOk());
  StatProgram program(Path(kStuckName));
  ASSERT_THAT(program.Start(signal_), IsOk());
  files_.WaitUntilStuckStats(1);
  // Only the program's thread takes it.
  ASSERT_THAT(bedrock::syscalls::kill(bedrock::syscalls::getpid(), SIGUSR1),
              IsOk());
  EXPECT_EQ(program.Errno(), EINTR);
  // The slot serves on.
  EXPECT_EQ(StatErrno(Path(kFileName)), 0);
}

TEST_F(RingConnectionTest, AStopEndsTheConnectionAndItsThreads) {
  EXPECT_EQ(StatErrno(Path(kFileName)), 0);
  EXPECT_THAT(Stop(), IsOk());
  // Waits for them.
  connection_.reset();
  EXPECT_EQ(StatErrno(Path(kFileName)), ENOTCONN);
}

TEST_F(RingConnectionTest, TheEndCancelsTheRequestsThatAreServed) {
  StatProgram program(Path(kStuckName));
  ASSERT_THAT(program.Start(signal_), IsOk());
  files_.WaitUntilStuckStats(1);
  ASSERT_THAT(Stop(), IsOk());
  EXPECT_EQ(program.Errno(), ECONNABORTED);
  // Would wait for the request for ever.
  connection_.reset();
}

TEST_F(RingConnectionTest, AThreadThatFailsEndsTheConnection) {
  StatProgram served(Path(kStuckName));
  ASSERT_THAT(served.Start(signal_), IsOk());
  files_.WaitUntilStuckStats(1);
  // A file that refuses the next command of a slot, the reply to the stat.
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor file,
                       bedrock::BackingOpenat(bedrock::DirFd::Cwd(),
                                              "/proc/self/exe", O_RDONLY));
  ASSERT_THAT(bedrock::syscalls::dup2(file, device_), IsOk());
  EXPECT_EQ(StatErrno(Path(kFileName)), ECONNABORTED);
  // The reader of the device may only start now, and then its failure is first:
  // the file holds no message.
  EXPECT_THAT(bedrock::GetErrnoFromStatus(Stop()),
              IsOkAndHolds(AnyOf(EOPNOTSUPP, EIO)));
  EXPECT_EQ(served.Errno(), ECONNABORTED);
  connection_.reset();
}

TEST_F(RingConnectionTest, AStartThatFailsEndsTheConnection) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device, OpenDevice());
  ASSERT_OK_AND_ASSIGN(std::string mountpoint, Mount(device));
  auto refuse = [](const dcfs::InitOffer &) {
    return absl::StatusOr<dcfs::InitChoice>(
        bedrock::ErrnoToStatus(EPROTO, "no choice"));
  };
  EXPECT_THAT(bedrock::GetErrnoFromStatus(
                  Connection::Start(device, mountpoint, refuse, files_, *pool_)
                      .status()),
              IsOkAndHolds(EPROTO));
  // `device` is still open.
  EXPECT_EQ(StatErrno(mountpoint), ENOTCONN);
  EXPECT_THAT(bedrock::BackingUmount2(mountpoint, MNT_DETACH), IsOk());
}

TEST_F(RingConnectionTest, AnUnmountEndsTheConnectionAndItsThreads) {
  ASSERT_THAT(bedrock::BackingUmount2(mountpoint_, 0), IsOk());
  mountpoint_.clear();
  EXPECT_THAT(connection_->Serve(stop_), IsOk());
  connection_.reset();
}

}  // namespace
}  // namespace fusewire

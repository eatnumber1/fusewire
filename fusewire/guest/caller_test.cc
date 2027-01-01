// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What Caller says of threads and processes that the test makes, by their real
// /proc. And what such a process has of a slot's memory.
#include "fusewire/caller.h"

#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
// The SIG* names: include-cleaner looks for them in <signal.h>, not
// <csignal>.
// NOLINTNEXTLINE(modernize-deprecated-headers): the names' header.
#include <signal.h>
// WUNTRACED: include-cleaner attributes the POSIX macros to this C header.
// NOLINTNEXTLINE(modernize-deprecated-headers): the macro is defined here.
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <future>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/log_entry.h"
#include "absl/log/log_sink.h"
#include "absl/log/log_sink_registry.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/capability_set.h"
#include "bedrock/credentials.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "bedrock/testonly/process.h"
#include "bedrock/testonly/thread_at_fsuid.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/proc_dir.h"
#include "fusewire/ring_slot.h"
#include "fusewire/testonly/fake_queue.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace fusewire {
namespace {

namespace syscalls = ::bedrock::syscalls;

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::bedrock::CapabilitySet;
using ::bedrock::CapFsetid;
using ::bedrock::Credentials;
using ::bedrock::FileDescriptor;
using ::bedrock::JoinUntilGone;
using ::bedrock::kThreadFsuid;
using ::bedrock::ThreadAtFsuid;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Property;
using ::testing::UnorderedElementsAreArray;

// chosen: the ids of a caller that is not root, each its own.
constexpr uid_t kCallerUid = 1000;
constexpr gid_t kCallerGid = 2000;

Caller CallerOf(pid_t thread, uid_t uid, gid_t gid = 0) {
  return Caller(dcfs::RequestHeader{
      .uid = uid, .gid = gid, .pid = static_cast<uint32_t>(thread)});
}

CapabilitySet Only(int capability) {
  CapabilitySet set;
  set.Add(capability);
  return set;
}

auto Is(CapabilitySet set) {
  return Property(&CapabilitySet::ToKernel, set.ToKernel());
}

// Collects the log lines at WARNING and above while it lives.
class WarningCapture : public absl::LogSink {
 public:
  WarningCapture() { absl::AddLogSink(this); }
  WarningCapture(const WarningCapture &) = delete;
  WarningCapture &operator=(const WarningCapture &) = delete;
  WarningCapture(WarningCapture &&) = delete;
  WarningCapture &operator=(WarningCapture &&) = delete;
  ~WarningCapture() override { absl::RemoveLogSink(this); }
  void Send(const absl::LogEntry &entry) override {
    if (entry.log_severity() >= absl::LogSeverity::kWarning) {
      lines.emplace_back(entry.text_message());
    }
  }
  std::vector<std::string> lines;
};

// A thread that does nothing until End.
class IdleThread {
 public:
  IdleThread()
      : thread_([this] {
          tid_.set_value(syscalls::gettid());
          done_.WaitForNotification();
        }),
        id_(tid_.get_future().get()) {}
  IdleThread(const IdleThread &) = delete;
  IdleThread &operator=(const IdleThread &) = delete;
  IdleThread(IdleThread &&) = delete;
  IdleThread &operator=(IdleThread &&) = delete;
  ~IdleThread() {
    if (thread_.joinable()) End();
  }

  pid_t id() const { return id_; }
  // The kernel hands ids out cyclically (alloc_pid's idr_alloc_cyclic,
  // kernel/pid.c, Linux v7.3-rc7), so this one names no task from here on.
  void End() {
    done_.Notify();
    JoinUntilGone(thread_, id_);
  }

 private:
  std::promise<pid_t> tid_;
  absl::Notification done_;
  std::thread thread_;
  pid_t id_ = 0;
};

class CallerTest : public ::testing::Test {
 protected:
  void SetUp() override { ASSERT_OK_AND_ASSIGN(proc_, dcfs::ProcDir::Open()); }

  dcfs::ProcDir proc_;
};

TEST_F(CallerTest, HasTheIdsOfTheRequestAndTheGroupsOfItsThread) {
  // chosen: more groups than the guest's root has.
  constexpr size_t kMostGroups = 64;
  std::vector<gid_t> before(kMostGroups);
  ASSERT_OK_AND_ASSIGN(
      int n,
      syscalls::getgroups(static_cast<int>(before.size()), before.data()));
  before.resize(static_cast<size_t>(n));
  // chosen: two groups that root is not in, and a umask.
  constexpr gid_t kMine[] = {4242, 4343};
  constexpr mode_t kUmask = 027;
  ASSERT_THAT(syscalls::setgroups(kMine), IsOk());
  WarningCapture capture;
  Caller caller(
      dcfs::RequestHeader{.uid = kCallerUid,
                          .gid = kCallerGid,
                          .pid = static_cast<uint32_t>(syscalls::getpid())},
      kUmask);
  Credentials read = caller.ReadCredentials(proc_);
  ASSERT_THAT(syscalls::setgroups(before), IsOk());
  EXPECT_EQ(caller.uid(), kCallerUid);
  EXPECT_EQ(caller.thread(), static_cast<uint32_t>(syscalls::getpid()));
  EXPECT_EQ(read.uid, kCallerUid);
  EXPECT_EQ(read.gid, kCallerGid);
  EXPECT_EQ(read.umask, kUmask);
  EXPECT_THAT(read.groups, UnorderedElementsAreArray(kMine));
  EXPECT_THAT(capture.lines, IsEmpty());
}

// The kernel sends pid 0 for a caller outside the daemon's pid namespace
// (fuse_request_init's pid_nr_ns, fs/fuse/req.c, Linux v7.3-rc7). It names
// no process, so nothing is looked up. Each warning comes once in 60 s, so no
// other test here may cause one of these.
TEST_F(CallerTest, WithoutAThreadHasNothingAndIsWarnedAbout) {
  Caller caller = CallerOf(0, kCallerUid, kCallerGid);
  WarningCapture capture;
  Credentials read = caller.ReadCredentials(proc_);
  EXPECT_EQ(read.uid, kCallerUid);
  EXPECT_EQ(read.gid, kCallerGid);
  EXPECT_THAT(read.groups, IsEmpty());
  EXPECT_TRUE(read.groups_unknown);
  EXPECT_FALSE(caller.HasCapFsetid(proc_));
  EXPECT_THAT(
      capture.lines,
      ElementsAre(HasSubstr("pid namespace: no supplementary groups known"),
                  HasSubstr("pid namespace: CAP_FSETID unverifiable")));

  EXPECT_THAT(caller.ModeCapabilitiesOver(proc_, 0, 0), Is(CapabilitySet()));
  EXPECT_FALSE(caller.IsShownAProgram(proc_));
  EXPECT_FALSE(caller.IsShownKilled(proc_));
  EXPECT_FALSE(caller.IsShownInAChownOfNobodyNew(proc_));
  std::array<char, 1> byte = {};
  EXPECT_THAT(caller.ReadMemory(0, byte),
              StatusIs(absl::StatusCode::kInternal));
}

// This process is root with every capability. A kernel caller that acts with
// other credentials shows its own uid in /proc, not the request's.
TEST_F(CallerTest, HasCapFsetidWhereProcShowsItForTheRequestsUid) {
  EXPECT_TRUE(CallerOf(syscalls::getpid(), 0).HasCapFsetid(proc_));
  EXPECT_FALSE(CallerOf(syscalls::getpid(), kCallerUid).HasCapFsetid(proc_));
  ThreadAtFsuid without(kThreadFsuid, CapFsetid::kDropped);
  EXPECT_FALSE(CallerOf(without.tid(), kThreadFsuid).HasCapFsetid(proc_));
}

TEST_F(CallerTest, InTheDaemonsNamespaceIsNoNamespacedHolder) {
  EXPECT_FALSE(
      CallerOf(syscalls::getpid(), 0).HasNamespacedCapFsetidOver(proc_, 0, 0));
}

constexpr uid_t kMapped = 2000;
constexpr uint32_t kUnmapped = 3000;

// A process of uid kThreadFsuid in a user namespace of its own that maps the
// uids kThreadFsuid and kMapped and the gid 0, with every capability there but
// `dropped`.
class NamespacedProcess {
 public:
  explicit NamespacedProcess(CapabilitySet dropped = {}) { Start(dropped); }
  ~NamespacedProcess() {
    here_ = FileDescriptor();
    int status = -1;
    EXPECT_THAT(syscalls::waitpid(child_, &status, 0), IsOkAndHolds(child_));
    EXPECT_EQ(status, 0);
  }
  NamespacedProcess(const NamespacedProcess &) = delete;
  NamespacedProcess &operator=(const NamespacedProcess &) = delete;
  NamespacedProcess(NamespacedProcess &&) = delete;
  NamespacedProcess &operator=(NamespacedProcess &&) = delete;

  pid_t pid() const { return child_; }

 private:
  static absl::Status Drop(CapabilitySet dropped) {
    ASSIGN_OR_RETURN(syscalls::CapabilitySets mine, syscalls::capget());
    mine.effective = CapabilitySet::FromKernel(mine.effective.ToKernel() &
                                               ~dropped.ToKernel());
    return syscalls::capset(mine);
  }

  void Start(CapabilitySet dropped) {
    ASSERT_OK_AND_ASSIGN(auto ends,
                         syscalls::socketpair(AF_UNIX, SOCK_STREAM, 0));
    auto &[here, there] = ends;
    ASSERT_OK_AND_ASSIGN(child_, syscalls::fork());
    if (child_ == 0) {
      char byte = 0;
      here = FileDescriptor();
      bool ok =
          syscalls::setresuid(kThreadFsuid, kThreadFsuid, kThreadFsuid).ok() &&
          syscalls::unshare(CLONE_NEWUSER).ok() && Drop(dropped).ok() &&
          bedrock::BackingWrite(there, &byte, 1).ok() &&
          bedrock::BackingRead(there, &byte, 1).ok();  // the end of the test
      syscalls::_exit(ok ? 0 : 1);
    }
    here_ = std::move(here);
    there = FileDescriptor();
    char byte = 0;
    ASSERT_THAT(bedrock::BackingRead(here_, &byte, 1), IsOkAndHolds(1));
    std::string uid_map =
        absl::StrCat("0 ", kThreadFsuid, " 1\n1 ", kMapped, " 1\n");
    for (auto [file, map] :
         {std::pair<std::string_view, std::string_view>("uid_map", uid_map),
          std::pair<std::string_view, std::string_view>("gid_map",
                                                        "0 0 1\n")}) {
      ASSERT_OK_AND_ASSIGN(
          FileDescriptor fd,
          syscalls::open(absl::StrCat("/proc/", child_, "/", file), O_WRONLY));
      ASSERT_THAT(bedrock::BackingWrite(fd, map.data(), map.size()), IsOk());
    }
  }

  FileDescriptor here_;
  pid_t child_ = -1;
};

// CAP_FOWNER counts by the owner's mapping alone, CAP_FSETID by the group's
// too.
TEST_F(CallerTest, CapabilitiesInItsOwnNamespaceGoByTheIdsItMaps) {
  NamespacedProcess process;
  CapabilitySet both = Only(CAP_FOWNER);
  both.Add(CAP_FSETID);
  struct Case {
    uid_t owner = 0;
    gid_t group = 0;
    CapabilitySet want;
  };
  for (const Case &c :
       {Case{.owner = kMapped, .group = 0, .want = both},
        Case{.owner = kMapped, .group = kUnmapped, .want = Only(CAP_FOWNER)},
        Case{.owner = kUnmapped, .group = 0, .want = CapabilitySet()}}) {
    SCOPED_TRACE(absl::StrCat(c.owner, ":", c.group));
    Caller caller = CallerOf(process.pid(), kThreadFsuid);
    EXPECT_THAT(caller.ModeCapabilitiesOver(proc_, c.owner, c.group),
                Is(c.want));
    EXPECT_EQ(caller.HasNamespacedCapFsetidOver(proc_, c.owner, c.group),
              c.want.Has(CAP_FSETID));
    EXPECT_EQ(caller.IsShownWithout(proc_, CAP_FOWNER, c.owner, c.group),
              !c.want.Has(CAP_FOWNER));
    EXPECT_FALSE(caller.IsShownWithoutAnywhere(proc_, CAP_FOWNER))
        << "held in its own namespace, whatever that maps";
  }
  // Another uid's request does not get what this one's process holds.
  EXPECT_THAT(CallerOf(process.pid(), kThreadFsuid + 1)
                  .ModeCapabilitiesOver(proc_, kMapped, 0),
              Is(CapabilitySet()));
}

TEST_F(CallerTest, HasInItsOwnNamespaceNoCapabilityThatItDropped) {
  NamespacedProcess process(Only(CAP_FOWNER));
  EXPECT_THAT(CallerOf(process.pid(), kThreadFsuid)
                  .ModeCapabilitiesOver(proc_, kMapped, kUnmapped),
              Is(CapabilitySet()));
}

// Not by a holder's credentials, by another uid's in its place, or by none.
TEST_F(CallerTest, IsShownWithoutOnlyByItsOwnCredentials) {
  ThreadAtFsuid thread(kThreadFsuid, CapFsetid::kDropped);
  WarningCapture capture;
  for (auto [pid, uid, want] : {std::tuple(thread.tid(), kThreadFsuid, true),
                                std::tuple(thread.tid(), uid_t{0}, false),
                                std::tuple(syscalls::getpid(), uid_t{0}, false),
                                std::tuple(pid_t{0}, uid_t{0}, false)}) {
    SCOPED_TRACE(absl::StrCat(pid, " ", uid));
    Caller caller = CallerOf(pid, uid);
    EXPECT_EQ(caller.IsShownWithout(proc_, CAP_FSETID, 0, 0), want);
    EXPECT_EQ(caller.IsShownWithoutAnywhere(proc_, CAP_FSETID), want);
  }
  EXPECT_THAT(capture.lines, IsEmpty());
}

// What decides it is the user namespace that a capability counts in, and for
// one that the thread does not hold, its mount table. Neither can be read once
// it is gone. That is said once a minute, so of the first here.
TEST_F(CallerTest, ACapabilityThatCannotBeJudgedIsTakenAsHeld) {
  constexpr int kHeldByNobody = 63;  // CapEff's last bit: no capability yet
  WarningCapture capture;
  for (int capability : {CAP_FOWNER, kHeldByNobody}) {
    IdleThread thread;
    Caller caller = CallerOf(thread.id(), 0);
    caller.ReadCredentials(proc_);
    thread.End();
    EXPECT_FALSE(caller.IsShownWithout(proc_, capability, 0, 0)) << capability;
  }
  EXPECT_THAT(capture.lines, ElementsAre(HasSubstr("taken as held")));
}

TEST_F(CallerTest, OnlyItsOwnCredentialsShowARootWithoutTheResource) {
  for (uid_t fsuid : {uid_t{0}, kThreadFsuid}) {
    std::promise<pid_t> tid;
    absl::Notification done;
    std::thread thread([&] {
      EXPECT_THAT(syscalls::setfsuid(fsuid), IsOk());
      absl::StatusOr<syscalls::CapabilitySets> sets = syscalls::capget();
      EXPECT_THAT(sets, IsOk());
      if (sets.ok()) {
        sets->effective.Remove(CAP_SYS_RESOURCE);
        EXPECT_THAT(syscalls::capset(*sets), IsOk());
      }
      tid.set_value(syscalls::gettid());
      done.WaitForNotification();
    });
    Credentials read =
        CallerOf(tid.get_future().get(), 0).ReadCredentials(proc_);
    done.Notify();
    thread.join();
    EXPECT_EQ(read.lacks_cap_sys_resource, fsuid == 0) << fsuid;
  }
}

TEST_F(CallerTest, ARootsResourceThatCannotBeJudgedIsTakenAsHeld) {
  IdleThread thread;
  Caller caller = CallerOf(thread.id(), 0);
  caller.ReadCredentials(proc_);
  thread.End();
  WarningCapture capture;
  EXPECT_FALSE(caller.ReadCredentials(proc_).lacks_cap_sys_resource);
  EXPECT_THAT(capture.lines,
              ElementsAre(AllOf(HasSubstr("CAP_SYS_RESOURCE unverifiable"),
                                HasSubstr("taken as held"))));
}

// The thread raised CAP_FSETID alone of the filesystem's capabilities and kept
// the rest of this process's.
TEST_F(CallerTest, HasTheCapabilitiesThatProcShowsForTheRequestsUid) {
  ThreadAtFsuid thread(kThreadFsuid, CapFsetid::kRaised);
  ASSERT_OK_AND_ASSIGN(syscalls::CapabilitySets mine, syscalls::capget());
  CapabilitySet shown = CapabilitySet::FromKernel(
      mine.effective.ToKernel() & ~bedrock::kFilesystemCapabilities.ToKernel());
  shown.Add(CAP_FSETID);
  EXPECT_THAT(
      CallerOf(thread.tid(), kThreadFsuid).ReadCredentials(proc_).capabilities,
      Is(shown));
  EXPECT_THAT(CallerOf(thread.tid(), kThreadFsuid + 1)
                  .ReadCredentials(proc_)
                  .capabilities,
              Is(CapabilitySet()));
}

TEST_F(CallerTest, RootsCapabilitiesAreReadOnlyWhenAskedFor) {
  ASSERT_OK_AND_ASSIGN(syscalls::CapabilitySets mine, syscalls::capget());
  Caller caller = CallerOf(syscalls::getpid(), 0);
  EXPECT_THAT(caller.ReadCredentials(proc_).capabilities, Is(CapabilitySet()));
  EXPECT_THAT(caller.ReadCredentialsWithRootsCapabilities(proc_).capabilities,
              Is(mine.effective));
}

// A thread that drops CAP_FSETID, with a nonzero fsuid, after the first answer
// is still the thread of that answer.
TEST_F(CallerTest, AllAnswersAreOfOneReadOfTheStatus) {
  std::promise<pid_t> tid;
  absl::Notification drop;
  absl::Notification dropped;
  absl::Notification done;
  std::thread thread([&] {
    tid.set_value(syscalls::gettid());
    drop.WaitForNotification();
    EXPECT_THAT(syscalls::setfsuid(kThreadFsuid), IsOk());
    dropped.Notify();
    done.WaitForNotification();
  });
  Caller caller = CallerOf(tid.get_future().get(), 0);
  caller.ReadCredentials(proc_);
  drop.Notify();
  dropped.WaitForNotification();
  EXPECT_TRUE(caller.HasCapFsetid(proc_));
  done.Notify();
  thread.join();
}

// It exited before /proc was read. Each warning comes once in 60 s, so no other
// test here may cause one of these.
TEST_F(CallerTest, ThatExitedHasNothingAndIsWarnedAbout) {
  IdleThread thread;
  thread.End();
  Caller root = CallerOf(thread.id(), 0);
  WarningCapture capture;
  EXPECT_THAT(root.ReadCredentials(proc_).groups, IsEmpty());
  EXPECT_FALSE(root.HasCapFsetid(proc_));
  EXPECT_FALSE(root.HasNamespacedCapFsetidOver(proc_, 0, 0));
  EXPECT_FALSE(root.IsShownWithout(proc_, CAP_FSETID, 0, 0));
  EXPECT_FALSE(root.IsShownWithoutAnywhere(proc_, CAP_FSETID));
  EXPECT_FALSE(root.IsShownAProgram(proc_));
  EXPECT_FALSE(root.IsShownInAChownOfNobodyNew(proc_));
  EXPECT_THAT(
      CallerOf(thread.id(), kThreadFsuid).ModeCapabilitiesOver(proc_, 0, 0),
      Is(CapabilitySet()));
  EXPECT_THAT(
      capture.lines,
      ElementsAre(
          HasSubstr("supplementary groups unreadable (NOT_FOUND"),
          HasSubstr("CAP_FSETID unverifiable (NOT_FOUND"),
          HasSubstr("its system call is not shown (NOT_FOUND"),
          HasSubstr("capabilities over the file's owner are unverifiable "
                    "(NOT_FOUND")));
}

TEST_F(CallerTest, IsShownAProgramUnlessItIsAKernelThread) {
  EXPECT_TRUE(CallerOf(syscalls::getpid(), 0).IsShownAProgram(proc_));
  // kernel/kthread.c:kthreadd, which init/main.c:rest_init starts second.
  constexpr pid_t kKthreadd = 2;
  EXPECT_FALSE(CallerOf(kKthreadd, 0).IsShownAProgram(proc_));
}

// A stopped child keeps the signals it is sent. One caller is asked throughout,
// so an answer that was kept would show.
// No proof, and none tried: what the kernel writes in the child's status
// decides, and a proof has no kernel. deadly_signal_test has how it is read.
TEST_F(CallerTest, IsShownKilledFromTheSignalThatEndsItsProgram) {
  ASSERT_OK_AND_ASSIGN(pid_t child, syscalls::fork());
  if (child == 0) {
    bedrock::LogIfFailed(syscalls::kill(syscalls::getpid(), SIGSTOP),
                         "the child is not stopped");
    syscalls::_exit(0);
  }
  int status = 0;
  ASSERT_THAT(syscalls::waitpid(child, &status, WUNTRACED), IsOk());
  Caller caller = CallerOf(child, 0);
  EXPECT_FALSE(caller.IsShownKilled(proc_));
  ASSERT_THAT(syscalls::kill(child, SIGTERM), IsOk());
  EXPECT_TRUE(caller.IsShownKilled(proc_));
  ASSERT_THAT(syscalls::kill(child, SIGKILL), IsOk());
  ASSERT_THAT(syscalls::waitpid(child, &status, 0), IsOk());
  EXPECT_FALSE(caller.IsShownKilled(proc_));
}

TEST_F(CallerTest, AThreadThatSleepsOtherwiseIsInNoChown) {
  IdleThread thread;
  EXPECT_FALSE(CallerOf(thread.id(), 0).IsShownInAChownOfNobodyNew(proc_));
}

// A caller that has not gone to sleep yet: whether one is met by chance is a
// race, so this one runs until the test waits for it to sleep.
TEST_F(CallerTest, AThreadThatStillRunsIsLookedAtOnceItSleeps) {
  std::string asker =
      absl::StrCat("/proc/self/task/", syscalls::gettid(), "/syscall");
  std::promise<pid_t> tid;
  std::atomic<bool> asking = false;
  absl::Notification done;
  auto runs = [&asker] {
    absl::StatusOr<std::string> call = bedrock::ReadFileToString(asker);
    return call.ok() && call->starts_with("running");
  };
  std::thread thread([&] {
    tid.set_value(syscalls::gettid());
    // It may not sleep, so it can wait for nothing by an event.
    while (!asking || runs()) {
    }
    done.WaitForNotification();
  });
  Caller caller = CallerOf(tid.get_future().get(), 0);
  asking = true;
  EXPECT_FALSE(caller.IsShownInAChownOfNobodyNew(proc_));
  done.Notify();
  thread.join();
}

TEST_F(CallerTest, ReadsTheThreadsMemoryOrNothing) {
  std::string there = "argument";
  std::string read(there.size(), 0);
  Caller caller = CallerOf(syscalls::getpid(), 0);
  // The kernel takes an address as a number.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): as just said.
  auto address = reinterpret_cast<uintptr_t>(there.data());
  ASSERT_THAT(caller.ReadMemory(address, read), IsOk());
  EXPECT_EQ(read, there);
  EXPECT_THAT(caller.ReadMemory(0, read),
              StatusIs(absl::StatusCode::kOutOfRange));
}

// What a slot tells it is not looked at.
class Ignorer final : public SlotOwner {
 public:
  void Fetched(RingSlot &, const absl::Status &) override {}
};

// The kernel copies a request to a page that it has not pinned, and a fork in
// that moment would have this process go on with another (bedrock/
// unforked_memory.h). What a child does not have, a fork did not touch. No
// proof tried: what a fork leaves out is the kernel's, whose code none here
// reads. In a guest, as some machines refuse clone3(2), and here, as no other
// thread has the lock that an error's text may need in the child.
TEST(RingSlotTest, AChildDoesNotHaveThePayload) {
  // Any file: nothing reads it.
  std::string path = ::testing::TempDir() + "/device.XXXXXX";
  ASSERT_OK_AND_ASSIGN(FileDescriptor device, syscalls::mkstemp(path));
  FakeQueue queue;
  Ignorer owner;
  constexpr uint16_t kQueue = 3;         // chosen: any.
  constexpr size_t kPayloadSize = 8192;  // chosen: two pages.
  RingSlot slot(device, kQueue, kPayloadSize, owner);
  slot.Fetch(queue);
  // The kernel only reads the address.
  void *payload = const_cast<char *>(queue.payload_buffer().data());
  // Not fork(2), after which a sanitizer may start a thread in the child, and
  // that map memory in the hole.
  ASSERT_OK_AND_ASSIGN(pid_t child, syscalls::clone3({}));
  if (child == 0) {
    unsigned char resident = 0;
    absl::Status mapped = syscalls::mincore(payload, 1, &resident);
    syscalls::_exit(bedrock::StatusToErrno(mapped) == ENOMEM ? 0 : 1);
  }
  int ended = -1;
  ASSERT_THAT(syscalls::waitpid(child, &ended, 0), IsOkAndHolds(child));
  EXPECT_EQ(ended, 0) << bedrock::DescribeWaitStatus(ended);
  queue.Fail(ENOTCONN);
}

}  // namespace
}  // namespace fusewire

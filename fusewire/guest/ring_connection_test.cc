// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A connection of the kernel that a RingServer serves, from its INIT to its
// end: what the tests beside the code can only show each half of.
//
// None of it can be proved here: what the kernel does with its queues, slots
// and connections takes a kernel, and crux-llvm runs neither it nor a second
// thread.

#include <asm-generic/errno.h>
// include-cleaner attributes sigset_t to this header, and SIG_BLOCK to
// <signal.h>, not <csignal>.
#include <bits/types/sigset_t.h>
// The same for struct iovec, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <linux/mount.h>
#include <linux/stat.h>
#include <sched.h>
// NOLINTNEXTLINE(modernize-deprecated-headers): the declarations' header.
#include <signal.h>
// include-cleaner looks for the W* macros in <stdlib.h>, not <cstdlib>.
// NOLINTNEXTLINE(modernize-deprecated-headers): the macros' header
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/poll.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "absl/synchronization/blocking_counter.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/ioctl_fuse_backing_open.h"  // IWYU pragma: keep
#include "bedrock/proc_file.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "bedrock/testonly/syscalls_extra.h"
#include "bedrock/thread.h"
#include "bedrock/unforked_memory.h"
#include "bedrock/whole_file.h"
#include "fusewire/backing_file.h"
#include "fusewire/connection.h"
#include "fusewire/connection_end.h"
#include "fusewire/cpu_share.h"
#include "fusewire/fuse_device.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/guest/ring_mount.h"
#include "fusewire/init_answer.h"
#include "fusewire/init_choice.h"
#include "fusewire/kernel_ring.h"
#include "fusewire/notices.h"
#include "fusewire/own_file.h"
#include "fusewire/own_requests.h"
#include "fusewire/ring_server.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/registered_buffer.h"
#include "ringwork/syscalls.h"
#include "test/qemu/guest/guest.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::_;
using ::testing::AnyOf;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Lt;
using ::testing::Not;
using ::testing::NotNull;
using ::testing::Optional;
using ::testing::SizeIs;

// The files of the mount, by node. A stat of the second one, and of the
// directory, waits until its request is cancelled. The kernel keeps the name
// and attributes of the third.
constexpr uint64_t kFile = 2;
constexpr uint64_t kStuck = 3;
constexpr uint64_t kKept = 4;
constexpr uint64_t kStuckDirectory = 5;
// One that asks for zero copy, and can be read and written. The kernel keeps
// its attributes, so that a read asks for nothing else.
constexpr uint64_t kPages = 6;
constexpr std::string_view kFileName = "file";
constexpr std::string_view kStuckName = "stuck";
constexpr std::string_view kKeptName = "kept";
constexpr std::string_view kStuckDirectoryName = "directory";
constexpr std::string_view kPagesName = "pages";
// chosen: some pages of any architecture's, and a part of one.
constexpr size_t kPagesSize = 200'005;
// 32 pages of 4 KiB, which the kernel lets a request have if the reply to
// FUSE_INIT names no number (fs/fuse/fuse_i.h: FUSE_DEFAULT_MAX_PAGES_PER_REQ).
constexpr uint32_t kLargestRequest = 131'072;
// chosen: longer than the test, in seconds.
constexpr uint64_t kKeptFor = 3600;
// What the names start with whose lookup waits so. There is no such file.
constexpr std::string_view kStuckLookup = "lookup";
// What the names start with whose lookup waits until kTogether of them do, and
// then finds nothing.
constexpr std::string_view kTogetherLookup = "together";
constexpr int kTogether = static_cast<int>(kSlotsOfQueue);
// A name whose lookup blocks its ring thread, which a server must not do.
constexpr std::string_view kBlockName = "block";
// A lookup of a name that begins so makes a call that blocks until
// ReleaseCalls.
constexpr std::string_view kCallLookup = "call";
// Does the one and then the other.
constexpr std::string_view kBlockThenCall = "call after block";
// A lookup that is served after all that was queued before it.
constexpr std::string_view kLastLookup = "last";
// Lookups that block their threads, of which the first then makes a call.
constexpr std::string_view kBlockInTurn = "turn";

mode_t TypeOf(uint64_t node) {
  return node == FUSE_ROOT_ID || node == kStuckDirectory ? S_IFDIR : S_IFREG;
}

// Answers a stat of the files, and a poll of the first. The kernel may keep
// nothing but of kKept and kPages.
class TestFiles final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest &slot) override
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    Record(slot.header());
    if (slot.header().opcode == FUSE_LOOKUP) co_return (co_await Lookup(slot));
    if (slot.header().opcode == FUSE_POLL) {
      fuse_poll_out poll = {};
      poll.revents = EventsFor(bedrock::Load<fuse_poll_in>(slot.op_header()));
      bedrock::Store(slot.reply_payload(), poll);
      co_return sizeof(poll);
    }
    if (slot.header().nodeid == kPages &&
        slot.header().opcode != FUSE_GETATTR) {
      co_return (co_await ServePages(slot));
    }
    if (slot.header().opcode != FUSE_GETATTR) {
      co_return bedrock::ErrnoToStatus(ENOSYS, "stat and poll are served");
    }
    uint64_t node = slot.header().nodeid;
    if (IsStuck(node)) {
      absl::Status waited = co_await unstuck_.Wait();
      if (!waited.ok()) co_return waited;
    }
    fuse_attr_out attr = AttributesOf(node);
    absl::Status held = co_await HoldTheFirstOfTheRoot(node, attr);
    if (!held.ok()) co_return held;
    bedrock::Store(slot.reply_payload(), attr);
    co_return sizeof(fuse_attr_out);
  }

  // If asked to: has the kernel keep the root's attributes, and holds the first
  // request for them.
  co::Co<absl::Status> HoldTheFirstOfTheRoot(uint64_t node, fuse_attr_out &attr)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    if (node != FUSE_ROOT_ID || !HoldsRoot()) co_return absl::OkStatus();
    attr.attr_valid = kKeptFor;
    if (!TakeRootHold()) co_return absl::OkStatus();
    co_return co_await root_release_.Wait();
  }

  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne> forgets) override
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    CountForgets(forgets);
    if (!holds_forgets_) co_return absl::OkStatus();
    RecordHeldForget();
    co_return co_await forgets_go_on_.Wait();
  }

  bool ForgetsFirst(const SlotRequest &) const override {
    return !holds_forgets_;
  }
  bool AfterQueued(const SlotRequest &slot) const override {
    return slot.header().opcode == FUSE_LOOKUP &&
           std::string_view(slot.payload().data()) == kLastLookup;
  }
  bool wants_order() const override { return wants_to_order; }
  // For the next connection.
  bool wants_to_order = false;
  // Has each forget from then on wait, and no request wait for it.
  void HoldForgets() { holds_forgets_ = true; }
  void ReleaseForgets() {
    holds_forgets_ = false;
    forgets_go_on_.Set();
  }
  // Waits for FailWork, or ends at once without has_work. It takes a turn of
  // the ring to end once it is cancelled.
  co::Co<absl::Status> Work() override ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    if (!has_work) co_return absl::OkStatus();
    CountWorkBegun();
    absl::Status waited = co_await work_fails_.Wait();
    absl::Status ended = co_await co::Shielded(TakeATurn());
    CountWorkEnded();
    if (!waited.ok()) co_return waited;
    if (!ended.ok()) co_return ended;
    co_return bedrock::ErrnoToStatus(work_errno, "the work of a test");
  }
  void FailWork() { work_fails_.Set(); }
  // For the next connection.
  bool has_work = true;
  // What it then fails with.
  int work_errno = EUCLEAN;
  void WaitUntilWorkBegins() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto begun = [this]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return works_begun_ > 0;
    };
    mutex_.Await(absl::Condition(&begun));
  }
  // How often Work has ended.
  int works_ended() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return works_ended_;
  }

  bool zero_copy() const override { return wants_zero_copy; }
  // For the next connection.
  bool wants_zero_copy = false;
  // The file that kPages reads and writes.
  bedrock::FileDescriptor pages_file;
  // How many reads and writes of it came since the last call: first those whose
  // data was in pages, and then those whose data was copied.
  std::pair<int, int> TakeReadsAndWrites()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return std::exchange(reads_and_writes_, {});
  }

  // Has each read of kPages from then on wait.
  void HoldReads() { holds_reads_ = true; }
  void ReleaseReads() { reads_go_on_.Set(); }
  // Waits until `count` reads and writes of it have come since
  // TakeReadsAndWrites.
  void WaitUntilReadsAndWrites(int count)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return reads_and_writes_.first + reads_and_writes_.second == count;
    };
    mutex_.Await(absl::Condition(&enough));
  }

  // Waits for that many calls of a kCallLookup, none of which returns. How many
  // of them the thread of the request makes itself.
  int WaitForCalls(int count) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return calls_ == count;
    };
    mutex_.Await(absl::Condition(&enough));
    return own_calls_;
  }
  // Whether a thread has made a call itself while a forget that it serves was
  // held.
  bool called_beside_forget() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return called_beside_forget_;
  }
  void ReleaseCalls() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    calls_released_ = std::numeric_limits<int>::max();
  }
  // Only the first `count`.
  void ReleaseCalls(int count) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    calls_released_ = count;
  }

  // Waits until `count` lookups have blocked their threads, those of before
  // Unblock too.
  void WaitUntilBlocked(int count) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return blocks_ >= count;
    };
    mutex_.Await(absl::Condition(&enough));
  }
  // Lets the longest blocked one go on.
  void Unblock() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++unblocked_;
  }

  // Waits until `count` closes and reads of kPages, and lookups of kLastLookup,
  // have come. Gives them in that order, a close as the number of its open,
  // from 1, and the others as 0.
  std::vector<uint64_t> WaitForClosesAndReads(size_t count)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return order_.size() >= count;
    };
    mutex_.Await(absl::Condition(&enough));
    return order_;
  }

  // The CPU that each request since the last call was served on.
  std::vector<int> TakeCpus() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return std::exchange(cpus_, {});
  }
  // How many requests for the numbers of statfs(2) came since the last call.
  int TakeStatfs() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return std::exchange(statfs_, 0);
  }
  void WaitUntilStuckStats(int count) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto enough = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return stuck_stats_ == count;
    };
    mutex_.Await(absl::Condition(&enough));
  }
  // Lets those that wait until they are cancelled go on.
  void Unstick() { unstuck_.Set(); }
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
  // Has the first request for the attributes of the root wait until
  // ReleaseRootGetattr, and has the kernel keep the root's attributes.
  void HoldRootGetattr() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    hold_root_ = true;
  }
  void WaitUntilRootHeld() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    mutex_.Await(absl::Condition(&root_held_));
  }
  void ReleaseRootGetattr() { root_release_.Set(); }
  // Has the request for the attributes of the root unmount `mountpoint`, the
  // first time, without MNT_DETACH.
  void UnmountAtRootGetattr(std::string mountpoint)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    to_unmount_ = std::move(mountpoint);
  }
  // How that went. Nothing if no such request has come.
  std::optional<absl::Status> unmounted()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return unmounted_;
  }
  // Whether a forget of the server's own node has come.
  bool forgot_own_node() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return forgot_own_node_;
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
  // All of kPages but its attributes.
  co::Co<absl::StatusOr<size_t>> ServePages(SlotRequest &slot)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    if (slot.header().opcode == FUSE_OPEN) {
      fuse_open_out opened = {};
      // A close then waits for nothing.
      opened.open_flags = FOPEN_IO_URING_ZERO_COPY | FOPEN_NOFLUSH;
      opened.fh = CountOpen();
      bedrock::Store(slot.reply_payload(), opened);
      co_return sizeof(opened);
    }
    if (slot.header().opcode == FUSE_RELEASE) {
      RecordOrder(bedrock::Load<fuse_release_in>(slot.op_header()).fh);
      co_return 0;
    }
    if (slot.header().opcode == FUSE_READ) co_return (co_await Read(slot));
    if (slot.header().opcode == FUSE_WRITE) co_return (co_await Write(slot));
    co_return bedrock::ErrnoToStatus(ENOSYS, "no more of it is served");
  }
  co::Co<absl::StatusOr<size_t>> Read(SlotRequest &slot)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    auto read = bedrock::Load<fuse_read_in>(slot.op_header());
    auto offset = static_cast<off_t>(read.offset);
    std::optional<co::syscalls::RegisteredBuffer> pages = slot.pages();
    CountReadOrWrite(pages.has_value());
    RecordOrder(0);
    if (holds_reads_) {
      absl::Status waited = co_await reads_go_on_.Wait();
      if (!waited.ok()) co_return waited;
    }
    if (pages.has_value()) {
      co_return (co_await co::syscalls::pread(pages_file, *pages, offset));
    }
    co_return (co_await co::syscalls::pread(
        pages_file, slot.reply_payload().data(), read.size, offset));
  }
  co::Co<absl::StatusOr<size_t>> Write(SlotRequest &slot)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    auto write = bedrock::Load<fuse_write_in>(slot.op_header());
    auto offset = static_cast<off_t>(write.offset);
    std::optional<co::syscalls::RegisteredBuffer> pages = slot.pages();
    CountReadOrWrite(pages.has_value());
    absl::StatusOr<size_t> size = 0;
    if (pages.has_value()) {
      size = co_await co::syscalls::pwrite(pages_file, *pages, offset);
    } else {
      size = co_await co::syscalls::pwrite(pages_file, slot.payload().data(),
                                           slot.payload().size(), offset);
    }
    if (!size.ok()) co_return size.status();
    fuse_write_out written = {};
    written.size = static_cast<uint32_t>(*size);
    bedrock::Store(slot.reply_payload(), written);
    co_return sizeof(written);
  }
  co::Co<absl::StatusOr<size_t>> Lookup(SlotRequest &slot)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    // The name ends in a NUL.
    std::string_view name = slot.payload().data();
    if (name == kLastLookup) RecordOrder(0);
    if (name.starts_with(kStuckLookup)) {
      CountStuckLookup();
      absl::Status waited = co_await unstuck_.Wait();
      if (!waited.ok()) co_return waited;
    }
    if (name.starts_with(kTogetherLookup)) {
      if (CountTogether() == kTogether) together_.Set();
      absl::Status waited = co_await together_.Wait();
      if (!waited.ok()) co_return waited;
    }
    if (BlocksAndCalls(name)) {
      pid_t thread = bedrock::syscalls::gettid();
      absl::StatusOr<int> called = co_await co::Blocking([this, thread] {
        Call(bedrock::syscalls::gettid() == thread);
        return 0;
      });
      if (!called.ok()) co_return called.status();
    }
    uint64_t node = NodeOf(name);
    if (node == 0) co_return bedrock::ErrnoToStatus(ENOENT, name);
    fuse_entry_out entry = {};
    entry.nodeid = node;
    entry.entry_valid = node == kKept ? kKeptFor : 0;
    entry.attr_valid = KeptFor(node);
    entry.attr.ino = entry.nodeid;
    entry.attr.mode = TypeOf(node);
    if (node == kPages) entry.attr.size = kPagesSize;
    CountLookup();
    bedrock::Store(slot.reply_payload(), entry);
    co_return sizeof(entry);
  }
  // The file of that name, or 0.
  static uint64_t NodeOf(std::string_view name) {
    if (name == kFileName) return kFile;
    if (name == kStuckName) return kStuck;
    if (name == kStuckDirectoryName) return kStuckDirectory;
    if (name == kPagesName) return kPages;
    return name == kKeptName ? kKept : 0;
  }
  static fuse_attr_out AttributesOf(uint64_t node) {
    fuse_attr_out attr = {};
    attr.attr_valid = KeptFor(node);
    attr.attr.ino = node;
    attr.attr.mode = TypeOf(node);
    if (node == kPages) attr.attr.size = kPagesSize;
    return attr;
  }
  static uint64_t KeptFor(uint64_t node) {
    return node == kKept || node == kPages ? kKeptFor : 0;
  }
  static bool IsStuck(uint64_t node) {
    return node == kStuck || node == kStuckDirectory;
  }
  void Record(const fuse_in_header &header)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    cpus_.push_back(sched_getcpu());
    if (header.opcode == FUSE_GETATTR && header.nodeid == FUSE_ROOT_ID &&
        !to_unmount_.empty()) {
      unmounted_ = bedrock::BackingUmount2(std::exchange(to_unmount_, {}), 0);
    }
    if (header.opcode == FUSE_STATFS) ++statfs_;
    if (header.opcode == FUSE_GETATTR && IsStuck(header.nodeid)) {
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
    int number = ++blocks_;
    auto unblocked = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return unblocked_ >= number;
    };
    mutex_.Await(absl::Condition(&unblocked));
  }
  // Blocks the thread if the lookup of `name` does. Whether it then calls.
  bool BlocksAndCalls(std::string_view name)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    bool in_turn = name.starts_with(kBlockInTurn);
    bool calls = in_turn ? IsFirstTurn() : name.starts_with(kCallLookup);
    if (in_turn || name == kBlockName || name == kBlockThenCall) BlockThread();
    return calls;
  }
  // Whether it is the first kBlockInTurn.
  bool IsFirstTurn() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return !std::exchange(had_turn_, true);
  }
  void Call(bool is_own) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    int number = ++calls_;
    if (is_own) {
      ++own_calls_;
      called_beside_forget_ |=
          forget_threads_.contains(bedrock::syscalls::gettid());
    }
    auto released = [&]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
      return calls_released_ >= number;
    };
    mutex_.Await(absl::Condition(&released));
  }
  void RecordHeldForget() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    forget_threads_.insert(bedrock::syscalls::gettid());
  }
  bool HoldsRoot() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return hold_root_;
  }
  // Whether this is the request that waits.
  bool TakeRootHold() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return !std::exchange(root_held_, true);
  }
  void CountLookup() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++lookups_;
  }
  void CountForgets(std::span<const dcfs::ForgetOne> forgets)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    for (const dcfs::ForgetOne &each : forgets) {
      if (each.nodeid == OwnFile::kNode) forgot_own_node_ = true;
      lookups_ -= each.nlookup;
    }
  }

  static co::Co<absl::Status> TakeATurn() {
    absl::StatusOr<int> ran = co_await co::Blocking([] { return 0; });
    co_return ran.status();
  }
  void CountWorkBegun() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++works_begun_;
  }
  void CountWorkEnded() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++works_ended_;
  }
  uint64_t CountOpen() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return ++opens_;
  }
  void RecordOrder(uint64_t what) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    order_.push_back(what);
  }
  void CountReadOrWrite(bool in_pages) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++(in_pages ? reads_and_writes_.first : reads_and_writes_.second);
  }
  void CountStuckLookup() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    ++stuck_lookups_;
  }
  int CountTogether() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return ++together_count_;
  }

  co::Event root_release_;
  co::Event unstuck_;
  co::Event together_;
  co::Event work_fails_;
  absl::Mutex mutex_;
  std::vector<int> cpus_ ABSL_GUARDED_BY(mutex_);
  int calls_ ABSL_GUARDED_BY(mutex_) = 0;
  int own_calls_ ABSL_GUARDED_BY(mutex_) = 0;
  // Those that serve a forget that is held.
  absl::flat_hash_set<pid_t> forget_threads_ ABSL_GUARDED_BY(mutex_);
  bool called_beside_forget_ ABSL_GUARDED_BY(mutex_) = false;
  int calls_released_ ABSL_GUARDED_BY(mutex_) = 0;
  std::atomic<bool> holds_forgets_ = false;
  co::Event forgets_go_on_;
  std::atomic<bool> holds_reads_ = false;
  co::Event reads_go_on_;
  uint64_t lookups_ ABSL_GUARDED_BY(mutex_) = 0;
  bool forgot_own_node_ ABSL_GUARDED_BY(mutex_) = false;
  bool hold_root_ ABSL_GUARDED_BY(mutex_) = false;
  bool root_held_ ABSL_GUARDED_BY(mutex_) = false;
  std::string to_unmount_ ABSL_GUARDED_BY(mutex_);
  std::optional<absl::Status> unmounted_ ABSL_GUARDED_BY(mutex_);
  int statfs_ ABSL_GUARDED_BY(mutex_) = 0;
  int stuck_stats_ ABSL_GUARDED_BY(mutex_) = 0;
  int blocks_ ABSL_GUARDED_BY(mutex_) = 0;
  int unblocked_ ABSL_GUARDED_BY(mutex_) = 0;
  bool had_turn_ ABSL_GUARDED_BY(mutex_) = false;
  int stuck_lookups_ ABSL_GUARDED_BY(mutex_) = 0;
  bool polled_ ABSL_GUARDED_BY(mutex_) = false;
  uint64_t poll_handle_ ABSL_GUARDED_BY(mutex_) = 0;
  bool readable_ ABSL_GUARDED_BY(mutex_) = false;
  int together_count_ ABSL_GUARDED_BY(mutex_) = 0;
  uint64_t opens_ ABSL_GUARDED_BY(mutex_) = 0;
  std::vector<uint64_t> order_ ABSL_GUARDED_BY(mutex_);
  std::pair<int, int> reads_and_writes_ ABSL_GUARDED_BY(mutex_);
  int works_begun_ ABSL_GUARDED_BY(mutex_) = 0;
  int works_ended_ ABSL_GUARDED_BY(mutex_) = 0;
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
  // Those of `next` go on after them, before the ring thread too.
  absl::Status Open(const cpu_set_t &cpu, Gate *absl_nullable next = nullptr) {
    arriving_.Wait();
    if (next != nullptr) next->arriving_.Wait();
    // It keeps the CPU until it has woken all of them.
    return bedrock::Thread::Start({.name = "gate", .affinity = cpu},
                                  [this, next] {
                                    SetPriority(2);
                                    open_.Notify();
                                    if (next != nullptr) next->open_.Notify();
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

// Learns from the log what became of the own file of a server that starts from
// now on.
class OwnFileOutcome {
 public:
  OwnFileOutcome() {
    EXPECT_CALL(log_, Log(_, _, HasSubstr(std::string(OwnFile::kMade))))
        .WillRepeatedly([this] {
          made_ = true;
          known_.Notify();
        });
    EXPECT_CALL(log_, Log(_, _, HasSubstr(std::string(OwnFile::kWithout))))
        .WillRepeatedly([this] { known_.Notify(); });
    log_.StartCapturingLogs();
  }
  // Waits until the server has the file or has given it up. Whether it has it.
  bool WaitUntilMade() {
    known_.WaitForNotification();
    return made_;
  }

 private:
  bool made_ = false;
  absl::Notification known_;
  absl::ScopedMockLog log_{absl::MockLogDefault::kIgnoreUnexpected};
};

// Has the kernel forget the names and inodes that nothing uses
// (proc_sys_vm(5)). The first time it may only take note of a name that was
// used twice (fs/dcache.c:dentry_lru_isolate, Linux v6.18).
absl::Status DropCaches() {
  constexpr std::string_view kSwitch = "/proc/sys/vm/drop_caches";
  RETURN_IF_ERROR(bedrock::WriteStringToFile(kSwitch, "2"));
  return bedrock::WriteStringToFile(kSwitch, "2");
}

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

// A program that writes `data` to the file `path` and reads it again, on a
// thread of its own.
class CopyProgram {
 public:
  CopyProgram(std::string path, std::string data)
      : path_(std::move(path)), data_(std::move(data)) {}

  absl::Status Start() {
    ASSIGN_OR_RETURN(
        bedrock::Thread thread,
        bedrock::Thread::Start({.name = "program"}, [this] { read_ = Run(); }));
    thread_.emplace(std::move(thread));
    return absl::OkStatus();
  }
  // Waits for its end, and gives what it read.
  absl::StatusOr<std::string> Read() {
    thread_.reset();
    return read_;
  }

 private:
  absl::StatusOr<std::string> Run() {
    {
      ASSIGN_OR_RETURN(
          bedrock::FileDescriptor file,
          bedrock::BackingOpenat(bedrock::DirFd::kCwd, path_, O_WRONLY));
      RETURN_IF_ERROR(
          bedrock::BackingPwrite(file, data_.data(), data_.size(), 0).status());
    }
    // This asks the server for all of it again, for its open doesn't say that
    // the kernel may keep any (FOPEN_KEEP_CACHE).
    return bedrock::ReadFileToString(path_);
  }

  const std::string path_;
  const std::string data_;
  absl::StatusOr<std::string> read_;
  // Last: it uses the members above.
  std::optional<bedrock::Thread> thread_;
};

// A program that reads `size` bytes of `file` at `offset`, on a thread of its
// own. `file` and `gate`, where it waits before, outlive it.
class ReadProgram {
 public:
  ReadProgram(const bedrock::FileDescriptor &file, size_t size, Gate &gate,
              off_t offset = 0)
      : file_(file), gate_(gate), offset_(offset), read_(size, '\0') {}

  absl::Status Start(const cpu_set_t &cpu) {
    ASSIGN_OR_RETURN(
        bedrock::Thread thread,
        bedrock::Thread::Start({.name = "program", .affinity = cpu}, [this] {
          gate_.Wait();
          size_ =
              bedrock::BackingPread(file_, read_.data(), read_.size(), offset_);
        }));
    thread_.emplace(std::move(thread));
    return absl::OkStatus();
  }
  // Waits for its end, and gives what it read.
  absl::StatusOr<std::string> Read() {
    thread_.reset();
    if (!size_.ok()) return size_.status();
    return read_.substr(0, *size_);
  }

 private:
  const bedrock::FileDescriptor &file_;
  Gate &gate_;
  const off_t offset_;
  std::string read_;
  absl::StatusOr<size_t> size_ = 0;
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

// The same, but a write may have `max_write` bytes. Keeps the flags that the
// kernel offers.
struct OfferSeen {
  absl::StatusOr<dcfs::InitChoice> operator()(const dcfs::InitOffer &offer) {
    flags = offer.flags;
    return dcfs::InitChoice{.grants = dcfs::InitGrants(offer),
                            .limits = {.max_write = max_write}};
  }
  // Whether the kernel can give a request's pages to the server.
  bool HasPools() const { return (flags & FUSE_HAS_IO_URING_BUFPOOL) != 0; }

  uint32_t max_write = 0;
  uint64_t flags = 0;
};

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
    ASSERT_OK_AND_ASSIGN(plan_, Plan());
    ASSERT_OK_AND_ASSIGN(stop_, bedrock::syscalls::eventfd(0));
    ASSERT_NO_FATAL_FAILURE(StartWithOwnFile());
  }

  // Start does not wait for the own file, and most tests are about a server
  // that has it.
  void StartWithOwnFile() {
    OwnFileOutcome file;
    ASSERT_THAT(StartConnection(), IsOk());
    ASSERT_TRUE(file.WaitUntilMade());
  }

  // Has the test start another connection, with a mount of its own, which has
  // `options`.
  void EndConnection(std::string_view options = "") {
    ASSERT_THAT(Stop(), IsOk());
    connection_.reset();
    ASSERT_THAT(bedrock::BackingUmount2(mountpoint_, 0), IsOk());
    ASSERT_OK_AND_ASSIGN(device_, OpenDevice());
    ASSERT_OK_AND_ASSIGN(mountpoint_, Mount(device_, options));
    ASSERT_OK_AND_ASSIGN(stop_, bedrock::syscalls::eventfd(0));
  }

  // For the CPUs that the calling thread may use.
  absl::StatusOr<std::vector<RingThread>> Plan() const {
    return one_thread_ ? OneRingThreadHere() : RingThreadsHere();
  }

  absl::Status StartConnection() {
    ASSIGN_OR_RETURN(std::vector<RingThread> plan, Plan());
    ASSIGN_OR_RETURN(connection_,
                     Connection::Start(device_, mountpoint_, &GrantNothingMore,
                                       plan, files_, *pool_));
    return absl::OkStatus();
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
  absl::StatusOr<EndedBy> Stop() {
    RETURN_IF_ERROR(bedrock::syscalls::eventfd_write(stop_, 1));
    return connection_->Serve(stop_);
  }

  std::string Path(std::string_view name) const {
    return absl::StrCat(mountpoint_, "/", name);
  }

  // Starts another connection, with zero copy where the kernel can, whose
  // kPages has `data`.
  void StartWithPages(OfferSeen &choose, const std::string &data) {
    ASSERT_NO_FATAL_FAILURE(EndConnection());
    files_.wants_zero_copy = true;
    std::string path = ::testing::TempDir() + "/pages.XXXXXX";
    ASSERT_OK_AND_ASSIGN(files_.pages_file, bedrock::syscalls::mkstemp(path));
    ASSERT_THAT(
        bedrock::BackingPwrite(files_.pages_file, data.data(), data.size(), 0),
        IsOkAndHolds(data.size()));
    // Not plan_, which has every CPU: the caller may be a thread that is bound
    // to one, for a server with threads there alone.
    ASSERT_OK_AND_ASSIGN(std::vector<RingThread> plan, Plan());
    OwnFileOutcome file;
    ASSERT_OK_AND_ASSIGN(
        connection_,
        Connection::Start(device_, mountpoint_, choose, plan, files_, *pool_));
    ASSERT_TRUE(file.WaitUntilMade());
  }

  // Starts the connection with the system call `number` refused to the calling
  // thread and to those that it starts from then on.
  void StartWithout(uint32_t number) {
    ASSERT_THAT(bedrock::RefuseSyscall(number, std::nullopt, EPERM, 0), IsOk());
    ASSERT_THAT(StartConnection(), IsOk());
  }

  // Has a stat of `stuck` wait in every slot that the queue of `cpu` starts
  // with, and in a few more, and then a stat of kFile on `cpu` end.
  void StatWhileOthersWait(std::string_view stuck, int cpu) {
    // chosen: a few more than the slots that it starts with.
    constexpr int kBurst = static_cast<int>(kSlotsOfQueue) + 8;
    cpu_set_t cpus = OnlyCpu(cpu);
    Gate gate(kBurst);
    std::vector<std::unique_ptr<StatProgram>> waiting;
    for (int i = 0; i < kBurst; ++i) {
      waiting.push_back(std::make_unique<StatProgram>(Path(stuck), &gate));
      ASSERT_THAT(waiting.back()->Start(signal_, cpus), IsOk());
    }
    ASSERT_THAT(gate.Open(cpus), IsOk());
    files_.WaitUntilStuckStats(kBurst);
    StatProgram program(Path(kFileName));
    ASSERT_THAT(program.Start(signal_, cpus), IsOk());
    EXPECT_EQ(program.Errno(), 0);
    ASSERT_THAT(Stop(), IsOk());
    for (const std::unique_ptr<StatProgram> &each : waiting) {
      EXPECT_EQ(each->Errno(), ECONNABORTED);
    }
  }

  // Has the kernel send forgets until it has woken each thread for one that
  // waited for a message: it wakes those in turn. All forgets are read but what
  // came after the last that a blocked thread was woken for.
  void SendAMessageToEachThread() {
    size_t threads = 0;
    for (const RingThread &planned : plan_) threads += planned.threads;
    for (size_t i = 0; i <= threads; ++i) {
      // The tests block threads of other CPUs.
      StatProgram program(Path(kFileName));
      ASSERT_THAT(program.Start(signal_, OnlyCpu(plan_[0].cpu)), IsOk());
      EXPECT_EQ(program.Errno(), 0);
      ASSERT_THAT(DropCaches(), IsOk());
    }
  }

  sigset_t signal_ = {};
  std::string mountpoint_;
  bedrock::FileDescriptor device_;
  bedrock::FileDescriptor stop_;
  TestFiles files_;
  absl_nullable std::unique_ptr<bedrock::BlockingPool> pool_;
  // Set by a test's constructor.
  bool one_thread_ = false;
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

// kPagesSize bytes.
std::string PagesData() {
  std::string data;
  data.reserve(kPagesSize);
  // chosen: a prime, so that no two pages are alike.
  constexpr size_t kPeriod = 251;
  while (data.size() < kPagesSize) {
    data.push_back(static_cast<char>(data.size() % kPeriod));
  }
  return data;
}

// The calls of programs on one CPU.
struct CallsCase {
  std::string_view name;
  // The CPU's place in the plan, or among the CPUs without the one thread.
  size_t place = 0;
  bool one_thread = false;
  bool zero_copy = false;
};
class CallsTest : public RingConnectionTest,
                  public ::testing::WithParamInterface<CallsCase> {
 protected:
  CallsTest() { one_thread_ = GetParam().one_thread; }
};

// No proof tried: crux-llvm runs no coroutine and no kernel.
// formal/cpu_ring.tla has the protocol, and nothing of the calls themselves.
// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(CallsTest, ThatNeverReturnHoldUpNobodyElse) {
  // Not SIG_DFL, which ends the process.
  ASSERT_THAT(bedrock::syscalls::sigaction(SIGUSR1, [](int) {}), IsOk());
  if (GetParam().zero_copy) {
    OfferSeen choose = {.max_write = kLargestRequest};
    ASSERT_NO_FATAL_FAILURE(StartWithPages(choose, PagesData()));
  }
  files_.WaitUntilWorkBegins();
  ASSERT_OK_AND_ASSIGN(std::vector<RingThread> here, RingThreadsHere());
  if (one_thread_) {
    std::erase_if(here, [this](const RingThread &each) {
      return each.cpu == plan_.front().cpu;
    });
  }
  ASSERT_GT(here.size(), GetParam().place);
  cpu_set_t cpu = OnlyCpu(here[GetParam().place].cpu);
  // How many calls the threads make themselves.
  int own = one_thread_ ? 0 : CpuShare::kMostThreads - 1;
  std::vector<std::unique_ptr<StatProgram>> calling;
  // The pool makes the last one, whose program alone gets a signal.
  for (int i = 1; i <= own + 1; ++i) {
    calling.push_back(
        std::make_unique<StatProgram>(Path(absl::StrCat(kCallLookup, i))));
    ASSERT_THAT(calling.back()->Start(i > own ? signal_ : sigset_t{}, cpu),
                IsOk());
    EXPECT_EQ(files_.WaitForCalls(i), std::min(i, own));
  }
  ASSERT_THAT(bedrock::syscalls::kill(bedrock::syscalls::getpid(), SIGUSR1),
              IsOk());
  // The first is served after the signal's message, and the second by the
  // thread that the message is for: no other is left.
  for (int i = 0; i < 2; ++i) {
    StatProgram program(Path(kFileName));
    ASSERT_THAT(program.Start(sigset_t{}, cpu), IsOk());
    EXPECT_EQ(program.Errno(), 0);
  }
  files_.ReleaseCalls();
  for (const std::unique_ptr<StatProgram> &each : calling) {
    EXPECT_THAT(each->Errno(), AnyOf(ENOENT, EINTR));
  }
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro code
INSTANTIATE_TEST_SUITE_P(
    Cpus, CallsTest,
    ::testing::Values(
        // A thread has the server's Work. It makes no call, and is the last one
        // that is woken.
        CallsCase{.name = "First"}, CallsCase{.name = "Second", .place = 1},
        // The thread serves the other requests while the pool makes the call.
        CallsCase{.name = "OneThreadForAll", .one_thread = true},
        CallsCase{.name = "ZeroCopy", .place = 1, .zero_copy = true}),
    [](const ::testing::TestParamInfo<CallsCase> &row) {
      return std::string(row.param.name);
    });

class OneThreadTest : public RingConnectionTest {
 protected:
  OneThreadTest() { one_thread_ = true; }

  // Opens kPages.
  absl::StatusOr<bedrock::FileDescriptor> Open() const {
    return bedrock::BackingOpenat(bedrock::DirFd::kCwd, Path(kPagesName),
                                  O_RDONLY);
  }
  // Closes `file` on `cpu`. The kernel has queued its RELEASE then.
  static absl::Status CloseOn(int cpu, bedrock::FileDescriptor file) {
    ASSIGN_OR_RETURN(cpu_set_t before, bedrock::syscalls::sched_getaffinity(0));
    RETURN_IF_ERROR(bedrock::syscalls::sched_setaffinity(0, OnlyCpu(cpu)));
    file = {};
    return bedrock::syscalls::sched_setaffinity(0, before);
  }
};

// The queues of two CPUs each have one. A program that closes a file, and then
// makes another request on another CPU, relies on it. No proof tried: crux-llvm
// runs no coroutine and no kernel. formal/ring_order.tla has the order.
TEST_F(OneThreadTest, RequestsOfTwoQueuesStartInTheOrderTheyCameIn) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor first, Open());
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor second, Open());
  // Both come while the thread is in no ring.
  StatProgram blocks(Path(kBlockName));
  ASSERT_THAT(blocks.Start(signal_), IsOk());
  files_.WaitUntilBlocked(1);
  ASSERT_THAT(CloseOn(1, std::move(first)), IsOk());
  ASSERT_THAT(CloseOn(0, std::move(second)), IsOk());
  files_.Unblock();
  EXPECT_THAT(files_.WaitForClosesAndReads(2), ElementsAre(1, 2));
  EXPECT_EQ(blocks.Errno(), ENOENT);
}

// Serves what AfterQueued names after all that came before it.
class AfterQueuedTest : public OneThreadTest {
 protected:
  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(OneThreadTest::SetUp());
    ASSERT_NO_FATAL_FAILURE(EndConnection());
    files_.wants_to_order = true;
    auto choose = [](const dcfs::InitOffer &offer)
        -> absl::StatusOr<dcfs::InitChoice> {
      // Else the kernel holds the closes back, whatever slots there are.
      return dcfs::InitChoice{.grants = dcfs::InitGrants(offer),
                              .limits = {.max_background = 4 * kTogether}};
    };
    ASSERT_OK_AND_ASSIGN(std::vector<RingThread> plan, Plan());
    cpu_ = plan.front().cpu;
    OwnFileOutcome file;
    ASSERT_OK_AND_ASSIGN(
        connection_, Connection::Start(device_, mountpoint_, choose, plan,
                                       files_, *pool_));
    ASSERT_TRUE(file.WaitUntilMade());
  }
  // Blocks the ring's thread in a request of its own CPU.
  void Block(StatProgram &blocks) {
    ASSERT_THAT(blocks.Start(signal_, OnlyCpu(cpu_)), IsOk());
    files_.WaitUntilBlocked(1);
  }
  // Has `last` make its request before the ring's thread goes on.
  void SendBefore(StatProgram &last, Gate &gate) {
    ASSERT_THAT(last.Start(signal_, OnlyCpu(cpu_)), IsOk());
    ASSERT_THAT(gate.Open(OnlyCpu(cpu_)), IsOk());
  }
  int OtherCpu() const { return cpu_ == 0 ? 1 : 0; }

  // The ring thread's.
  int cpu_ = 0;
};

// More closes than their queue has slots, so the last ones come only as others
// are answered, and the lookup before them. The one that blocks is in another
// queue: the commit of its reply would fetch a close, which would come before
// the first ones. (Closes are in no order among themselves.) No proof tried: crux-llvm runs no
// coroutine and no kernel. formal/ring_wait.tla has the wait.
TEST_F(AfterQueuedTest, ARequestWaitsForThoseThatHadNoSlot) {
  constexpr uint64_t kCloses = kTogether + 8;
  std::vector<bedrock::FileDescriptor> files;
  std::vector<uint64_t> order;
  for (uint64_t i = 1; i <= kCloses; ++i) {
    ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor file, Open());
    files.push_back(std::move(file));
    order.push_back(i);
  }
  order.push_back(0);
  StatProgram blocks(Path(kBlockName));
  ASSERT_NO_FATAL_FAILURE(Block(blocks));
  for (bedrock::FileDescriptor &file : files) {
    ASSERT_THAT(CloseOn(OtherCpu(), std::move(file)), IsOk());
  }
  Gate gate(1);
  StatProgram last(Path(kLastLookup), &gate);
  ASSERT_NO_FATAL_FAILURE(SendBefore(last, gate));
  files_.Unblock();
  EXPECT_THAT(files_.WaitForClosesAndReads(kCloses + 1),
              ElementsAreArray(order));
  EXPECT_EQ(last.Errno(), ENOENT);
  EXPECT_EQ(blocks.Errno(), ENOENT);
}

// The lookup waits for a slot, and the kernel sends it with the commit that
// frees one, before the close that it sends by task work. No proof tried, as
// above.
TEST_F(AfterQueuedTest, ARequestWaitsForThoseThatItPassedInTheKernel) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor file, Open());
  // With the one that blocks they have every slot of the CPU.
  std::vector<std::unique_ptr<StatProgram>> waiting;
  for (int i = 1; i < kTogether; ++i) {
    waiting.push_back(std::make_unique<StatProgram>(
        Path(absl::StrCat(kStuckLookup, i))));
    ASSERT_THAT(waiting.back()->Start(signal_, OnlyCpu(cpu_)), IsOk());
  }
  files_.WaitUntilStuckLookups(kTogether - 1);
  StatProgram blocks(Path(kBlockName));
  ASSERT_NO_FATAL_FAILURE(Block(blocks));
  ASSERT_THAT(CloseOn(OtherCpu(), std::move(file)), IsOk());
  Gate gate(1);
  StatProgram last(Path(kLastLookup), &gate);
  ASSERT_NO_FATAL_FAILURE(SendBefore(last, gate));
  files_.Unblock();
  EXPECT_THAT(files_.WaitForClosesAndReads(2), ElementsAre(1, 0));
  EXPECT_EQ(last.Errno(), ENOENT);
  EXPECT_EQ(blocks.Errno(), ENOENT);
  files_.Unstick();
  for (const std::unique_ptr<StatProgram> &each : waiting) {
    EXPECT_EQ(each->Errno(), ENOENT);
  }
}

// Where the kernel can, the read's data is in pages, and that is no reason to
// serve it first. No proof tried, as above.
TEST_F(OneThreadTest, AReadIntoPagesStartsAfterWhatCameBeforeIt) {
  OfferSeen choose = {.max_write = kLargestRequest};
  std::string data = PagesData();
  ASSERT_NO_FATAL_FAILURE(StartWithPages(choose, data));
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor closed, Open());
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor file, Open());
  // One request, of no more than what it wants.
  ASSERT_THAT(bedrock::BackingPosixFadvise(file, 0, 0, POSIX_FADV_RANDOM),
              IsOk());
  constexpr size_t kPage = 4096;
  StatProgram blocks(Path(kBlockName));
  ASSERT_THAT(blocks.Start(signal_), IsOk());
  files_.WaitUntilBlocked(1);
  // The ring thread's, so that the read goes before that does.
  int cpu = files_.TakeCpus().back();
  ASSERT_THAT(CloseOn(cpu, std::move(closed)), IsOk());
  Gate gate(1);
  ReadProgram reads(file, kPage, gate);
  ASSERT_THAT(reads.Start(OnlyCpu(cpu)), IsOk());
  ASSERT_THAT(gate.Open(OnlyCpu(cpu)), IsOk());
  files_.Unblock();
  EXPECT_THAT(files_.WaitForClosesAndReads(2), ElementsAre(1, 0));
  EXPECT_THAT(reads.Read(), IsOkAndHolds(Eq(data.substr(0, kPage))));
  EXPECT_EQ(files_.TakeReadsAndWrites().first, choose.HasPools() ? 1 : 0);
  EXPECT_EQ(blocks.Errno(), ENOENT);
}

// Its pages are in the ring of the thread that the request came to, so that
// thread serves it, and the pool makes the call. No proof tried: what becomes
// of a page is the kernel's. formal/cpu_ring.tla has who serves it.
TEST_F(RingConnectionTest, AReadIntoPagesIsServedByTheThreadThatItCameTo) {
  ASSERT_GT(plan_.size(), 1);
  OfferSeen choose = {.max_write = kLargestRequest};
  std::string data = PagesData();
  ASSERT_NO_FATAL_FAILURE(StartWithPages(choose, data));
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor file,
      bedrock::BackingOpenat(bedrock::DirFd::kCwd, Path(kPagesName), O_RDONLY));
  cpu_set_t cpu = OnlyCpu(plan_[1].cpu);
  StatProgram calls(Path(kBlockThenCall));
  ASSERT_THAT(calls.Start(signal_, cpu), IsOk());
  files_.WaitUntilBlocked(1);
  // The read comes before that thread makes its call.
  Gate gate(1);
  ReadProgram reads(file, data.size(), gate);
  ASSERT_THAT(reads.Start(cpu), IsOk());
  ASSERT_THAT(gate.Open(cpu), IsOk());
  files_.Unblock();
  EXPECT_EQ(files_.WaitForCalls(1), choose.HasPools() ? 0 : 1);
  EXPECT_THAT(reads.Read(), IsOkAndHolds(Eq(data)));
  files_.ReleaseCalls();
  EXPECT_EQ(calls.Errno(), ENOENT);
}

// One thread has the first slots and is in a call, so another one has both
// those and the new ones. No proof tried, as above.
TEST_F(RingConnectionTest, ReadsIntoPagesInNewSlotsHavePlacesOfTheirOwn) {
  ASSERT_GT(plan_.size(), 1);
  OfferSeen choose = {.max_write = kLargestRequest};
  std::string data = PagesData();
  ASSERT_NO_FATAL_FAILURE(StartWithPages(choose, data));
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor file,
      bedrock::BackingOpenat(bedrock::DirFd::kCwd, Path(kPagesName), O_RDONLY));
  // One request for each read, of no more than what it wants.
  ASSERT_THAT(bedrock::BackingPosixFadvise(file, 0, 0, POSIX_FADV_RANDOM),
              IsOk());
  cpu_set_t cpu = OnlyCpu(plan_[1].cpu);
  StatProgram calls(Path(kCallLookup));
  ASSERT_THAT(calls.Start(signal_, cpu), IsOk());
  ASSERT_EQ(files_.WaitForCalls(1), 1);
  files_.HoldReads();
  // chosen: a few more than the slots that there are at first.
  constexpr int kReads = static_cast<int>(kSlotsOfQueue) + 4;
  constexpr size_t kPage = 4096;
  static_assert(kReads * kPage <= kPagesSize);
  Gate gate(kReads);
  std::vector<std::unique_ptr<ReadProgram>> reads;
  for (size_t i = 0; i < kReads; ++i) {
    reads.push_back(std::make_unique<ReadProgram>(
        file, kPage, gate, static_cast<off_t>(i * kPage)));
    ASSERT_THAT(reads.back()->Start(cpu), IsOk());
  }
  ASSERT_THAT(gate.Open(cpu), IsOk());
  files_.WaitUntilReadsAndWrites(kReads);
  files_.ReleaseReads();
  for (size_t i = 0; i < kReads; ++i) {
    EXPECT_THAT(reads[i]->Read(),
                IsOkAndHolds(Eq(data.substr(i * kPage, kPage))));
  }
  files_.ReleaseCalls();
  EXPECT_EQ(calls.Errno(), ENOENT);
}

// Nor does it leave the reply to a thread that runs. No proof tried, as above.
TEST_F(RingConnectionTest, AReadIntoPagesIsAnsweredByTheThreadThatServedIt) {
  ASSERT_GT(plan_.size(), 1);
  OfferSeen choose = {.max_write = kLargestRequest};
  std::string data = PagesData();
  ASSERT_NO_FATAL_FAILURE(StartWithPages(choose, data));
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor file,
      bedrock::BackingOpenat(bedrock::DirFd::kCwd, Path(kPagesName), O_RDONLY));
  cpu_set_t cpu = OnlyCpu(plan_[1].cpu);
  // The slots of the calls are free again once a third thread is blocked. They
  // are two, as one reply is left to that thread, and the next one sends both.
  constexpr int kCalls = 2;
  std::vector<std::unique_ptr<StatProgram>> calling;
  for (int i = 1; i <= kCalls; ++i) {
    calling.push_back(
        std::make_unique<StatProgram>(Path(absl::StrCat(kCallLookup, i))));
    ASSERT_THAT(calling.back()->Start(signal_, cpu), IsOk());
    ASSERT_EQ(files_.WaitForCalls(i), i);
  }
  StatProgram blocks(Path(kBlockName));
  ASSERT_THAT(blocks.Start(signal_, cpu), IsOk());
  files_.WaitUntilBlocked(1);
  files_.ReleaseCalls();
  for (const std::unique_ptr<StatProgram> &each : calling) {
    EXPECT_EQ(each->Errno(), ENOENT);
  }
  Gate gate(1);
  ReadProgram reads(file, data.size(), gate);
  ASSERT_THAT(reads.Start(cpu), IsOk());
  ASSERT_THAT(gate.Open(cpu), IsOk());
  // The reply to one that is copied may be left.
  if (!choose.HasPools()) files_.Unblock();
  EXPECT_THAT(reads.Read(), IsOkAndHolds(Eq(data)));
  if (choose.HasPools()) files_.Unblock();
  EXPECT_EQ(blocks.Errno(), ENOENT);
}

// The forget could not go on while its thread is in a call. No proof tried, as
// above.
TEST_F(RingConnectionTest, AThreadThatServesAForgetMakesNoCall) {
  ASSERT_EQ(StatErrno(Path(kFileName)), 0);
  files_.HoldForgets();
  ASSERT_THAT(DropCaches(), IsOk());
  files_.WaitUntilForgotten();
  // On each CPU, as any thread may serve it, and until each thread of it had
  // one.
  std::vector<std::unique_ptr<StatProgram>> calling;
  for (const RingThread &thread : plan_) {
    for (size_t i = 0; i < CpuShare::kMostThreads; ++i) {
      calling.push_back(std::make_unique<StatProgram>(
          Path(absl::StrCat(kCallLookup, calling.size()))));
      ASSERT_THAT(calling.back()->Start(signal_, OnlyCpu(thread.cpu)), IsOk());
      files_.WaitForCalls(static_cast<int>(calling.size()));
    }
  }
  EXPECT_FALSE(files_.called_beside_forget());
  files_.ReleaseCalls();
  files_.ReleaseForgets();
  for (const std::unique_ptr<StatProgram> &each : calling) {
    EXPECT_EQ(each->Errno(), ENOENT);
  }
}

// The kernel wakes one thread for a message. No proof tried, as above.
TEST_F(RingConnectionTest, AMessageForAThreadInACallIsReadByAnother) {
  ASSERT_GT(plan_.size(), 1);
  cpu_set_t cpu = OnlyCpu(plan_[1].cpu);
  StatProgram calls(Path(kBlockThenCall));
  ASSERT_THAT(calls.Start(signal_, cpu), IsOk());
  files_.WaitUntilBlocked(1);
  ASSERT_NO_FATAL_FAILURE(SendAMessageToEachThread());
  files_.Unblock();
  files_.WaitForCalls(1);
  files_.WaitUntilForgotten();
  StatProgram program(Path(kFileName));
  ASSERT_THAT(program.Start(signal_, cpu), IsOk());
  EXPECT_EQ(program.Errno(), 0);
  files_.ReleaseCalls();
  EXPECT_EQ(calls.Errno(), ENOENT);
}

// They have come to the slots of the thread that is about to make a call. A
// message for a thread in a call is read then too, but the kernel also shows it
// to the thread that runs, so this does not pin that one wakes itself for it:
// DESIGN.md, "Calls that block". No proof tried, as above.
TEST_F(RingConnectionTest, RequestsBeforeACallGoToTheOtherThreads) {
  ASSERT_GT(plan_.size(), 1);
  cpu_set_t cpu = OnlyCpu(plan_[1].cpu);
  StatProgram calls(Path(kBlockThenCall));
  ASSERT_THAT(calls.Start(signal_, cpu), IsOk());
  files_.WaitUntilBlocked(1);
  // Both requests have come before that thread makes its call, and it gives
  // them to the others.
  constexpr int kTurns = 2;
  constexpr int kBlocks = kTurns + 1;
  Gate gate(kTurns);
  std::vector<std::unique_ptr<StatProgram>> turns;
  for (int i = 0; i < kTurns; ++i) {
    turns.push_back(std::make_unique<StatProgram>(
        Path(absl::StrCat(kBlockInTurn, i)), &gate));
    ASSERT_THAT(turns.back()->Start(signal_, cpu), IsOk());
  }
  ASSERT_THAT(gate.Open(cpu), IsOk());
  files_.Unblock();
  // A second thread has the first of them, and the one that called the other.
  files_.WaitUntilBlocked(2);
  files_.ReleaseCalls(1);
  files_.WaitUntilBlocked(kBlocks);
  ASSERT_NO_FATAL_FAILURE(SendAMessageToEachThread());
  files_.Unblock();
  files_.WaitForCalls(2);
  files_.Unblock();
  files_.WaitUntilForgotten();
  files_.ReleaseCalls();
  EXPECT_EQ(calls.Errno(), ENOENT);
  for (const std::unique_ptr<StatProgram> &each : turns) {
    EXPECT_EQ(each->Errno(), ENOENT);
  }
}

// Each thread has made a call in its last turn, for which it ended its wait for
// messages. The thread with the server's Work would make none, so there is no
// Work. No proof tried, as above.
TEST_F(RingConnectionTest, AMessageIsReadAfterEachThreadHasMadeACall) {
  ASSERT_NO_FATAL_FAILURE(EndConnection());
  files_.has_work = false;
  ASSERT_NO_FATAL_FAILURE(StartWithOwnFile());
  ASSERT_EQ(StatErrno(Path(kFileName)), 0);
  int calls = 0;
  for (size_t i = 0; i < plan_.size(); ++i) {
    cpu_set_t cpu = OnlyCpu(plan_[i].cpu);
    // All threads but one call, and that one is blocked.
    std::vector<std::unique_ptr<StatProgram>> calling;
    while (calling.size() + 1 < CpuShare::kMostThreads) {
      calling.push_back(std::make_unique<StatProgram>(
          Path(absl::StrCat(kCallLookup, calling.size()))));
      ASSERT_THAT(calling.back()->Start(signal_, cpu), IsOk());
      ++calls;
      ASSERT_EQ(files_.WaitForCalls(calls), calls);
    }
    StatProgram blocks(Path(kBlockName));
    ASSERT_THAT(blocks.Start(signal_, cpu), IsOk());
    files_.WaitUntilBlocked(static_cast<int>(i) + 1);
    // All but one of the calls return. They are an even number: a thread leaves
    // its reply to the blocked one, which runs, and the next one sends both.
    files_.ReleaseCalls(calls - 1);
    std::unique_ptr<StatProgram> last = std::move(calling.back());
    calling.pop_back();
    for (const std::unique_ptr<StatProgram> &each : calling) {
      EXPECT_EQ(each->Errno(), ENOENT);
    }
    files_.Unblock();
    EXPECT_EQ(blocks.Errno(), ENOENT);
    // The kernel gives the next request to the slot that was freed last, that
    // of the thread that was blocked. So that one calls too.
    StatProgram also(Path(kCallLookup));
    ASSERT_THAT(also.Start(signal_, cpu), IsOk());
    ++calls;
    ASSERT_EQ(files_.WaitForCalls(calls), calls);
    files_.ReleaseCalls(calls);
    EXPECT_EQ(last->Errno(), ENOENT);
    EXPECT_EQ(also.Errno(), ENOENT);
  }
  ASSERT_THAT(DropCaches(), IsOk());
  files_.WaitUntilForgotten();
}

// A thread with replies and a held no-op looks at its ring before it waits, and
// may find there that a message has come. No proof tried, as above.
TEST_F(RingConnectionTest, AMessageThatComesDuringATurnIsRead) {
  ASSERT_GT(plan_.size(), 1);
  cpu_set_t other = OnlyCpu(plan_[0].cpu);
  cpu_set_t cpu = OnlyCpu(plan_[1].cpu);
  // A call leaves no-ops with the queue.
  files_.ReleaseCalls();
  StatProgram calls(Path(kCallLookup));
  ASSERT_THAT(calls.Start(signal_, cpu), IsOk());
  ASSERT_EQ(calls.Errno(), ENOENT);
  size_t threads = 0;
  for (const RingThread &planned : plan_) threads += planned.threads;
  // The kernel wakes those that wait in turn, so one of these messages is for
  // the thread that is blocked, and there is no other then.
  for (size_t i = 0; i <= threads; ++i) {
    StatProgram program(Path(kFileName));
    ASSERT_THAT(program.Start(signal_, other), IsOk());
    ASSERT_EQ(program.Errno(), 0);
    StatProgram blocks(Path(kBlockName));
    ASSERT_THAT(blocks.Start(signal_, cpu), IsOk());
    files_.WaitUntilBlocked(static_cast<int>(i) + 1);
    ASSERT_THAT(DropCaches(), IsOk());
    files_.Unblock();
    EXPECT_EQ(blocks.Errno(), ENOENT);
    files_.WaitUntilForgotten();
  }
}

TEST_F(RingConnectionTest, ARequestIsServedHoweverManyOfItsCpuWait) {
  StatWhileOthersWait(kStuckName, plan_.front().cpu);
}

class WithoutOwnFileTest
    : public RingConnectionTest,
      public ::testing::WithParamInterface<std::string_view> {};

// With a sysctl of inotify at 0 the server cannot make its own file: it has
// no instance, or looks the name up and cannot watch it. It then asks by
// OwnRequests. The file system does not see those requests, and does see
// those of programs. Nor does it see a forget of the server's own node, which
// the kernel drops when it has no watch. The guest is a virtual machine.
// No proof: crux-llvm runs no kernel and no second thread. None tried.
// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(WithoutOwnFileTest, ARequestIsServedHoweverManyWaitForADirectory) {
  ASSERT_NO_FATAL_FAILURE(EndConnection());
  std::string limit = absl::StrCat("/proc/sys/fs/inotify/", GetParam());
  ASSERT_OK_AND_ASSIGN(std::string before, bedrock::ReadProcFile(limit));
  absl::Cleanup restore = [&] {
    EXPECT_THAT(bedrock::WriteStringToFile(limit, before), IsOk());
  };
  ASSERT_THAT(bedrock::WriteStringToFile(limit, "0"), IsOk());
  {
    OwnFileOutcome file;
    ASSERT_THAT(StartConnection(), IsOk());
    ASSERT_FALSE(file.WaitUntilMade());
  }

  EXPECT_THAT(bedrock::GetErrnoFromStatus(
                  bedrock::syscalls::statfs(mountpoint_).status()),
              IsOkAndHolds(ENOSYS));
  EXPECT_EQ(files_.TakeStatfs(), 1);

  ASSERT_EQ(StatErrno(Path(kFileName)), 0);
  ASSERT_THAT(DropCaches(), IsOk());
  // TestFiles::ForgetsFirst, so this is served after every forget that the
  // drop queued. chosen: a name that is not there, so that no lookup counts.
  EXPECT_EQ(StatErrno(Path("other")), ENOENT);
  EXPECT_EQ(files_.lookups(), 0);
  EXPECT_FALSE(files_.forgot_own_node());

  // It can't fill its slots, so the pool makes the call.
  files_.ReleaseCalls();
  EXPECT_EQ(StatErrno(Path(kCallLookup)), ENOENT);
  EXPECT_EQ(files_.WaitForCalls(1), 0);

  StatWhileOthersWait(kStuckDirectoryName, plan_.front().cpu);
  EXPECT_EQ(files_.TakeStatfs(), 0);
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro code
INSTANTIATE_TEST_SUITE_P(
    Limits, WithoutOwnFileTest,
    ::testing::Values(std::string_view("max_user_watches"),
                      std::string_view("max_user_instances")),
    [](const ::testing::TestParamInfo<std::string_view> &row) {
      return std::string(row.param);
    });

// The walk to the server's own file holds the mount that it goes through, so
// it goes through a copy of it: a program may unmount meanwhile. With
// default_permissions the walk first asks the file system for the attributes
// of the root (fs/fuse/dir.c:fuse_permission), and nothing else does so before
// Start has returned. The connection then ends by itself.
// No proof: what an unmount finds busy takes a kernel. None tried.
TEST_F(RingConnectionTest, AProgramCanUnmountWhileStartMakesTheOwnFile) {
  ASSERT_NO_FATAL_FAILURE(EndConnection("default_permissions"));
  files_.UnmountAtRootGetattr(mountpoint_);
  ASSERT_NO_FATAL_FAILURE(StartWithOwnFile());
  ASSERT_THAT(files_.unmounted(), Optional(IsOk()));
  mountpoint_.clear();
  EXPECT_THAT(connection_->Serve(stop_), IsOk());
}

// Mounts it where no path leads: whoever has the descriptor has the mount.
absl::StatusOr<bedrock::FileDescriptor> MountDetached(
    const bedrock::FileDescriptor &device) {
  namespace syscalls = bedrock::syscalls;
  ASSIGN_OR_RETURN(bedrock::FileDescriptor context,
                   syscalls::fsopen("fuse", 0));
  // Each as text, as mount(2) takes them: until Linux 7.1 "fd" is a number here
  // too (fs/fuse/inode.c:fuse_fs_parameters).
  for (std::string_view option :
       absl::StrSplit(bedrock::FuseMountData(device), ',')) {
    std::pair<std::string_view, std::string_view> named =
        absl::StrSplit(option, absl::MaxSplits('=', 1));
    RETURN_IF_ERROR(syscalls::fsconfig(context, FSCONFIG_SET_STRING,
                                       named.first, named.second));
  }
  RETURN_IF_ERROR(syscalls::fsconfig(context, FSCONFIG_CMD_CREATE));
  return syscalls::fsmount(context, 0, 0);
}

// A daemon may start on a mount that has no place yet, by its descriptor, and
// give it one once it is served. The server's own file is then made through a
// copy of the detached mount (fs/namespace.c:may_copy_tree, Linux v6.18), and
// an unmount still finds nothing busy.
// No proof: what may be copied and unmounted takes a kernel. None tried.
TEST_F(RingConnectionTest, AMountWithoutAPlaceIsServedAndGetsTheOwnFile) {
  ASSERT_NO_FATAL_FAILURE(EndConnection());
  std::string place = std::exchange(mountpoint_, "");
  ASSERT_THAT(bedrock::BackingUmount2(place, 0), IsOk());
  ASSERT_OK_AND_ASSIGN(device_, OpenDevice());
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor mount, MountDetached(device_));
  mountpoint_ = bedrock::ProcFdPath(mount);
  ASSERT_NO_FATAL_FAILURE(StartWithOwnFile());
  ASSERT_THAT(bedrock::syscalls::move_mount(mount, "", bedrock::DirFd::Cwd(),
                                            place, MOVE_MOUNT_F_EMPTY_PATH),
              IsOk());
  mountpoint_ = place;
  mount = bedrock::FileDescriptor();
  EXPECT_EQ(StatErrno(Path(kFileName)), 0);
  ASSERT_THAT(bedrock::BackingUmount2(mountpoint_, 0), IsOk());
  mountpoint_.clear();
  EXPECT_THAT(connection_->Serve(stop_), IsOkAndHolds(EndedBy::kOthers));
}

// Without a copy of the mount the server makes no file of its own, and asks by
// OwnRequests. The filter stays on the thread that starts the connection.
// No proof: crux-llvm runs no kernel and no seccomp filter. None tried.
TEST_F(RingConnectionTest, AStartThatCannotCopyTheMountServesAllTheSame) {
  ASSERT_NO_FATAL_FAILURE(EndConnection());
  {
    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(_, _, HasSubstr(std::string(OwnFile::kWithout))));
    log.StartCapturingLogs();
    ASSERT_THAT(bedrock::Thread::Start({.name = "start"},
                                       [this] { StartWithout(SYS_open_tree); }),
                IsOk());
  }
  ASSERT_THAT(connection_, NotNull());
  EXPECT_EQ(StatErrno(Path(kFileName)), 0);
}

// Start returns while the walk to the own file is held, at the root's
// attributes. Requests wait from before the file is there, where ustat(2)
// cannot bring them a slot. Then its lookup takes the slot that the full queue
// got, and the threads look for what waits. Only the own file can bring them:
// ustat(2) is refused, and no other regular file is served.
// No proof: it takes the kernel's queues and a second thread, which crux-llvm
// does not run. None tried.
TEST_F(RingConnectionTest, ARequestThatWaitedBeforeTheFileIsServedOnceItIs) {
  ASSERT_NO_FATAL_FAILURE(EndConnection("default_permissions"));
  files_.HoldRootGetattr();
  cpu_set_t cpu = OnlyCpu(plan_.front().cpu);
  std::optional<bedrock::Thread> starter;
  absl::Notification started;
  ASSERT_OK_AND_ASSIGN(
      bedrock::Thread thread,
      bedrock::Thread::Start({.name = "start", .affinity = cpu},
                             [this, &started] {
                               StartWithout(SYS_ustat);
                               started.Notify();
                             }));
  starter.emplace(std::move(thread));
  started.WaitForNotification();
  files_.WaitUntilRootHeld();
  // Its walk has the root's attributes, which the kernel then keeps. chosen: a
  // name that is not there, so that the server has served no regular file.
  StatProgram first(Path("other"));
  ASSERT_THAT(first.Start(signal_, cpu), IsOk());
  EXPECT_EQ(first.Errno(), ENOENT);
  // chosen: a few more than the slots that the queue starts with.
  constexpr int kBurst = kTogether + 8;
  Gate gate(kBurst);
  std::vector<std::unique_ptr<StatProgram>> waiting;
  for (int i = 0; i < kBurst; ++i) {
    waiting.push_back(std::make_unique<StatProgram>(
        Path(absl::StrCat(kStuckLookup, i)), &gate));
    ASSERT_THAT(waiting.back()->Start(signal_, cpu), IsOk());
  }
  ASSERT_THAT(gate.Open(cpu), IsOk());
  // One slot serves the held request.
  files_.WaitUntilStuckLookups(kTogether - 1);
  files_.ReleaseRootGetattr();
  files_.WaitUntilStuckLookups(kBurst);
  ASSERT_THAT(Stop(), IsOk());
  for (const std::unique_ptr<StatProgram> &each : waiting) {
    EXPECT_EQ(each->Errno(), ECONNABORTED);
  }
}

// As under taskset(1): the queue of the other CPU goes to the thread of this
// one.
TEST_F(RingConnectionTest, ARequestIsServedHoweverManyWaitOnACpuWithoutThread) {
  ASSERT_GT(plan_.size(), 1);
  ASSERT_NO_FATAL_FAILURE(EndConnection());
  ASSERT_THAT(bedrock::Thread::Start(
                  {.name = "start", .affinity = OnlyCpu(plan_[0].cpu)},
                  [this] { StartWithOwnFile(); }),
              IsOk());
  ASSERT_THAT(connection_, NotNull());
  StatWhileOthersWait(kStuckName, plan_[1].cpu);
}

// As above. That thread has the queue for itself. No proof tried: what becomes
// of a page is the kernel's.
TEST_F(RingConnectionTest, AReadIntoPagesIsServedOnACpuWithoutThread) {
  ASSERT_GT(plan_.size(), 1);
  OfferSeen choose = {.max_write = kLargestRequest};
  std::string data = PagesData();
  ASSERT_THAT(bedrock::Thread::Start(
                  {.name = "start", .affinity = OnlyCpu(plan_[0].cpu)},
                  [&] { StartWithPages(choose, data); }),
              IsOk());
  ASSERT_THAT(connection_, NotNull());
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor file,
      bedrock::BackingOpenat(bedrock::DirFd::kCwd, Path(kPagesName), O_RDONLY));
  cpu_set_t cpu = OnlyCpu(plan_[1].cpu);
  Gate gate(1);
  ReadProgram reads(file, data.size(), gate);
  ASSERT_THAT(reads.Start(cpu), IsOk());
  ASSERT_THAT(gate.Open(cpu), IsOk());
  EXPECT_THAT(reads.Read(), IsOkAndHolds(Eq(data)));
}

// That it is cancelled at another end, and is no failure then, is in all the
// other tests: TearDown.
class FailingWorkTest : public RingConnectionTest,
                        public ::testing::WithParamInterface<int> {};

// No proof tried: crux-llvm runs no coroutine and no kernel.
// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(FailingWorkTest, EndsTheConnection) {
  ASSERT_GT(plan_.size(), 1);
  EXPECT_EQ(StatErrno(Path(kFileName)), 0);
  files_.work_errno = GetParam();
  files_.FailWork();
  EXPECT_THAT(bedrock::GetErrnoFromStatus(connection_->Serve(stop_).status()),
              IsOkAndHolds(GetParam()));
  // It ran on one thread only.
  EXPECT_EQ(files_.works_ended(), 1);
  connection_.reset();
  // The mount is still there.
  EXPECT_EQ(StatErrno(Path(kFileName)), ENOTCONN);
}

// ECANCELED is no failure only once it is cancelled.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro code
INSTANTIATE_TEST_SUITE_P(Errors, FailingWorkTest,
                         ::testing::Values(EUCLEAN, ECANCELED));

// With the largest write as its parameter. Where that is smaller than a request
// can be, the server doesn't know the size of the kernel's buffers, and copies.
class LargestWriteTest : public RingConnectionTest,
                         public ::testing::WithParamInterface<uint32_t> {};

// No proof tried: what becomes of a page is the kernel's, and the proofs have
// no stand-in for the ring.
// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(LargestWriteTest, WithZeroCopyTheDataIsInPagesWhereTheKernelCan) {
  OfferSeen choose = {.max_write = GetParam()};
  std::string data = PagesData();
  ASSERT_NO_FATAL_FAILURE(StartWithPages(choose, std::string(data.size(), 0)));
  CopyProgram program(Path(kPagesName), data);
  ASSERT_THAT(program.Start(), IsOk());
  EXPECT_THAT(program.Read(), IsOkAndHolds(Eq(data)));
  auto [in_pages, copied] = files_.TakeReadsAndWrites();
  bool can = choose.HasPools() && GetParam() == kLargestRequest;
  EXPECT_THAT(can ? copied : in_pages, Eq(0));
  EXPECT_THAT(can ? in_pages : copied, Ge(2));
  // The other requests have their payloads in the pool, and a queue still gets
  // a slot more for each that waits.
  StatWhileOthersWait(kStuckName, plan_.back().cpu);
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro code
INSTANTIATE_TEST_SUITE_P(Sizes, LargestWriteTest,
                         ::testing::Values(kLargestRequest, 0));

// A pool of buffers of 64 MiB has 63, for the kernel takes less than 4 GiB.
// Once in a process, as the warning comes only once.
// No proof tried: crux-llvm runs no coroutine and no kernel.
TEST_F(RingConnectionTest, AQueueWithoutRoomServesOnceARequestHasEnded) {
  ASSERT_NO_FATAL_FAILURE(EndConnection());
  files_.wants_zero_copy = true;
  constexpr uint32_t kBuffer = 67'108'864;
  constexpr int kBuffers = 63;
  OfferSeen choose = {.max_write = kBuffer};
  absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
  absl::Notification full;
  EXPECT_CALL(
      log, Log(absl::LogSeverity::kWarning, _, HasSubstr("it can't have more")))
      .WillRepeatedly([&full] { full.Notify(); });
  log.StartCapturingLogs();
  OwnFileOutcome file;
  ASSERT_OK_AND_ASSIGN(
      connection_,
      Connection::Start(device_, mountpoint_, choose, plan_, files_, *pool_));
  ASSERT_TRUE(file.WaitUntilMade());
  cpu_set_t cpu = OnlyCpu(plan_.front().cpu);
  std::vector<std::unique_ptr<StatProgram>> stuck;
  for (int i = 0; i < kBuffers; ++i) {
    stuck.push_back(
        std::make_unique<StatProgram>(Path(absl::StrCat(kStuckLookup, i))));
    ASSERT_THAT(stuck.back()->Start(signal_, cpu), IsOk());
  }
  files_.WaitUntilStuckLookups(kBuffers);
  if (choose.HasPools()) full.WaitForNotification();
  StatProgram program(Path(kFileName));
  ASSERT_THAT(program.Start(signal_, cpu), IsOk());
  files_.Unstick();
  EXPECT_EQ(program.Errno(), 0);
  for (const std::unique_ptr<StatProgram> &each : stuck) {
    EXPECT_EQ(each->Errno(), ENOENT);
  }
}

// No proof tried: crux-llvm runs no coroutine and no kernel.
TEST_F(RingConnectionTest, TheEndWaitsForTheServersWork) {
  files_.WaitUntilWorkBegins();
  ASSERT_THAT(Stop(), IsOk());
  EXPECT_EQ(files_.works_ended(), 1);
}

// The first slots all become free at once, just when the thread has given the
// queue one more: then it serves nothing, and yet more requests wait than those
// slots take.
TEST_F(RingConnectionTest, ARequestIsServedAlsoIfNoneIsWhenItsSlotIsAdded) {
  cpu_set_t cpu = OnlyCpu(plan_.front().cpu);
  // chosen: a few more than the slots that it starts with.
  constexpr int kStuckOnes = kTogether + 8;
  Gate gate(kTogether);
  std::vector<std::unique_ptr<StatProgram>> together;
  for (int i = 0; i < kTogether; ++i) {
    together.push_back(std::make_unique<StatProgram>(
        Path(absl::StrCat(kTogetherLookup, i)), &gate));
    ASSERT_THAT(together.back()->Start(signal_, cpu), IsOk());
  }
  Gate stuck_gate(kStuckOnes);
  std::vector<std::unique_ptr<StatProgram>> stuck;
  for (int i = 0; i < kStuckOnes; ++i) {
    stuck.push_back(std::make_unique<StatProgram>(
        Path(absl::StrCat(kStuckLookup, i)), &stuck_gate));
    ASSERT_THAT(stuck.back()->Start(signal_, cpu), IsOk());
  }
  ASSERT_THAT(gate.Open(cpu, &stuck_gate), IsOk());
  files_.WaitUntilStuckLookups(kStuckOnes);
  for (const std::unique_ptr<StatProgram> &each : together) {
    EXPECT_EQ(each->Errno(), ENOENT);
  }
  ASSERT_THAT(Stop(), IsOk());
  for (const std::unique_ptr<StatProgram> &each : stuck) {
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
  ASSERT_THAT(DropCaches(), IsOk());
  files_.WaitUntilForgotten();
}

// How often the calling thread has given its CPU up to wait
// (proc_pid_status(5), voluntary_ctxt_switches).
absl::StatusOr<int> WaitsOfThread() {
  ASSIGN_OR_RETURN(std::string status,
                   bedrock::ReadProcFile("/proc/thread-self/status"));
  for (std::string_view line : absl::StrSplit(status, '\n')) {
    int waits = 0;
    if (absl::ConsumePrefix(&line, "voluntary_ctxt_switches:") &&
        absl::SimpleAtoi(line, &waits)) {
      return waits;
    }
  }
  return bedrock::InternalErrorBuilder() << "no count of waits: " << status;
}

// Serves a connection on a thread of its own, and counts that one's waits.
class ServingThread {
 public:
  ServingThread(Connection &connection, const bedrock::FileDescriptor &stop)
      : connection_(connection), stop_(stop) {}

  absl::Status Start() {
    ASSIGN_OR_RETURN(
        bedrock::Thread thread,
        bedrock::Thread::Start({.name = "server"}, [this] { Serve(); }));
    thread_.emplace(std::move(thread));
    serves_.WaitForNotification();
    return absl::OkStatus();
  }
  // Has the connection end, and gives how often the thread waited until then.
  absl::StatusOr<int> Stop() {
    RETURN_IF_ERROR(bedrock::syscalls::eventfd_write(stop_, 1));
    thread_.reset();
    RETURN_IF_ERROR(served_);
    ASSIGN_OR_RETURN(int before, before_);
    ASSIGN_OR_RETURN(int after, after_);
    return after - before;
  }

 private:
  void Serve() {
    before_ = WaitsOfThread();
    serves_.Notify();
    served_ = connection_.Serve(stop_).status();
    after_ = WaitsOfThread();
  }

  Connection &connection_;
  const bedrock::FileDescriptor &stop_;
  absl::Notification serves_;
  absl::Status served_ = absl::UnknownError("not served");
  absl::StatusOr<int> before_ = 0;
  absl::StatusOr<int> after_ = 0;
  // Last: it uses the members above.
  std::optional<bedrock::Thread> thread_;
};

// No proof tried: it is about whom the kernel wakes.
TEST_F(RingConnectionTest, TheThreadThatWaitsForTheEndSleepsUntilThen) {
  // chosen: far more than the waits for the end and for the threads.
  constexpr int kForgets = 100;
  ServingThread server(*connection_, stop_);
  ASSERT_THAT(server.Start(), IsOk());
  for (int i = 0; i < kForgets; ++i) {
    EXPECT_EQ(StatErrno(Path(kFileName)), 0);
    EXPECT_THAT(DropCaches(), IsOk());
    files_.WaitUntilForgotten();
  }
  EXPECT_THAT(server.Stop(), IsOkAndHolds(Lt(kForgets / 2)));
}

TEST_F(RingConnectionTest, ARequestIsServedAfterTheForgetsBeforeIt) {
  ASSERT_GT(plan_.size(), 1);
  ASSERT_EQ(StatErrno(Path(kFileName)), 0);
  ASSERT_EQ(files_.lookups(), 1);
  // The first thread reads the device, and now cannot.
  StatProgram blocks(Path(kBlockName));
  ASSERT_THAT(blocks.Start(signal_, OnlyCpu(plan_[0].cpu)), IsOk());
  files_.WaitUntilBlocked(1);
  ASSERT_THAT(DropCaches(), IsOk());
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
  EXPECT_THAT(Stop(), IsOkAndHolds(EndedBy::kStop));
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
  EXPECT_THAT(bedrock::GetErrnoFromStatus(Stop().status()),
              IsOkAndHolds(AnyOf(EOPNOTSUPP, EIO)));
  EXPECT_EQ(served.Errno(), ECONNABORTED);
  connection_.reset();
}

// poll(2) refuses more descriptors than the process may have.
// No proof: what ends with the connection takes a kernel. None tried.
TEST_F(RingConnectionTest, AWaitThatFailsEndsTheConnection) {
  ASSERT_OK_AND_ASSIGN(rlimit files,
                       bedrock::syscalls::getrlimit(RLIMIT_NOFILE));
  ASSERT_THAT(bedrock::syscalls::setrlimit(
                  RLIMIT_NOFILE, {.rlim_cur = 1, .rlim_max = files.rlim_max}),
              IsOk());
  absl::Status served = connection_->Serve(stop_).status();
  ASSERT_THAT(bedrock::syscalls::setrlimit(RLIMIT_NOFILE, files), IsOk());
  EXPECT_THAT(bedrock::GetErrnoFromStatus(served), IsOkAndHolds(EINVAL));
  connection_.reset();
  EXPECT_EQ(StatErrno(Path(kFileName)), ENOTCONN);
}

TEST_F(RingConnectionTest, AStartThatFailsEndsTheConnection) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device, OpenDevice());
  ASSERT_OK_AND_ASSIGN(std::string mountpoint, Mount(device));
  auto refuse = [](const dcfs::InitOffer &) {
    return absl::StatusOr<dcfs::InitChoice>(
        bedrock::ErrnoToStatus(EPROTO, "no choice"));
  };
  EXPECT_THAT(
      bedrock::GetErrnoFromStatus(
          Connection::Start(device, mountpoint, refuse, plan_, files_, *pool_)
              .status()),
      IsOkAndHolds(EPROTO));
  // `device` is still open.
  EXPECT_EQ(StatErrno(mountpoint), ENOTCONN);
  EXPECT_THAT(bedrock::BackingUmount2(mountpoint, MNT_DETACH), IsOk());
}

TEST_F(RingConnectionTest, AnUnmountEndsTheConnectionAndItsThreads) {
  ASSERT_THAT(bedrock::BackingUmount2(mountpoint_, 0), IsOk());
  mountpoint_.clear();
  EXPECT_THAT(connection_->Serve(stop_), IsOkAndHolds(EndedBy::kOthers));
  connection_.reset();
}

// Has the kernel send `device` a request of OwnRequests, and crashes when it is
// there. It has no ring, whose threads would answer the request too soon. That
// a ring does not outlive a crash is for ringwork's tests.
absl::Status CrashWithARequestOfItsOwn(const bedrock::FileDescriptor &device,
                                       dev_t mount, int cpu) {
  ASSIGN_OR_RETURN(bedrock::UnforkedMemory buffer,
                   bedrock::UnforkedMemory::OfSize(FUSE_MIN_READ_BUFFER));
  RETURN_IF_ERROR(dcfs::ReadFuseDevice(device, buffer).status());
  struct {
    fuse_out_header header;
    fuse_init_out body;
  } init = {};
  init.header.len = sizeof(init);
  init.header.unique = bedrock::Load<fuse_in_header>(buffer.bytes()).unique;
  init.body.major = FUSE_KERNEL_VERSION;
  init.body.minor = FUSE_KERNEL_MINOR_VERSION;
  // Half of `buffer`, which has to have room for a write and its headers.
  init.body.max_write = FUSE_MIN_READ_BUFFER / 2;
  std::array<struct iovec, 1> parts = {
      iovec{.iov_base = &init, .iov_len = sizeof(init)}};
  RETURN_IF_ERROR(dcfs::WriteFuseDevice(device, parts));
  OwnRequests requests(mount);
  RETURN_IF_ERROR(requests.Ask(cpu));
  RETURN_IF_ERROR(dcfs::ReadFuseDevice(device, buffer).status());
  std::abort();
}

// Otherwise every program that uses the mount waits for ever. A crash, not a
// kill, because the threads of a process that dumps core wait for each other.
TEST(OwnRequestsTest, AServerThatCrashesAsItServesOneEndsTheConnection) {
  std::string mountpoint;
  pid_t child = 0;
  {
    ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device, OpenDevice());
    ASSERT_OK_AND_ASSIGN(mountpoint, Mount(device));
    ASSERT_OK_AND_ASSIGN(
        struct statx root,
        bedrock::BackingStatx(bedrock::DirFd::Cwd(), mountpoint,
                              AT_STATX_DONT_SYNC, STATX_TYPE));
    ASSERT_OK_AND_ASSIGN(std::vector<RingThread> plan, RingThreadsHere());
    ASSERT_OK_AND_ASSIGN(child, bedrock::syscalls::fork());
    if (child == 0) {
      bedrock::LogIfFailed(
          CrashWithARequestOfItsOwn(
              device, makedev(root.stx_dev_major, root.stx_dev_minor),
              plan.front().cpu),
          "the server that crashes");
      bedrock::syscalls::_exit(1);
    }
  }
  int status = 0;
  ASSERT_THAT(bedrock::syscalls::waitpid(child, &status, 0), IsOk());
  EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT) << status;
  EXPECT_EQ(StatErrno(mountpoint), ENOTCONN);
  EXPECT_THAT(bedrock::BackingUmount2(mountpoint, MNT_DETACH), IsOk());
}

TEST(OwnRequestsTest, AskForACpuThatTheProcessMayNotUseIsEinval) {
  OwnRequests requests(0);
  // No machine that runs this has the last CPU that a mask can name.
  EXPECT_THAT(bedrock::GetErrnoFromStatus(requests.Ask(CPU_SETSIZE - 1)),
              IsOkAndHolds(EINVAL));
}

// Whether the kernel of `device` knew a backing file `id`, which it then ends.
absl::StatusOr<bool> EndBackingFile(const bedrock::FileDescriptor &device,
                                    int32_t id) {
  auto number = static_cast<uint32_t>(id);
  absl::Status ended =
      bedrock::BackingIoctl<FUSE_DEV_IOC_BACKING_CLOSE>(device, &number)
          .status();
  if (bedrock::StatusToErrno(ended) == ENOENT) return false;
  if (!ended.ok()) return ended;
  return true;
}

// No proof tried: it is about what the kernel keeps.
TEST(BackingFileTest, TheKernelKnowsItForAsLongAsItLives) {
  ASSERT_THAT(bedrock::WriteStringToFile(kKernelRingSwitch, "1"), IsOk());
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device, OpenDevice());
  ASSERT_OK_AND_ASSIGN(std::string mountpoint, Mount(device));
  absl::Cleanup unmount = [&] {
    EXPECT_THAT(bedrock::BackingUmount2(mountpoint, MNT_DETACH), IsOk());
  };
  std::string path = absl::StrCat(dcfs::TestTmp(), "/backing");
  ASSERT_THAT(bedrock::WriteStringToFile(path, "text"), IsOk());
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor file,
      bedrock::BackingOpenat(bedrock::DirFd::Cwd(), path, O_PATH));
  // Before the kernel is granted passthrough.
  EXPECT_THAT(
      bedrock::GetErrnoFromStatus(BackingFile::Of(device, file).status()),
      IsOkAndHolds(EPERM));

  auto grant = [](const dcfs::InitOffer &offer) {
    dcfs::InitGrants grants(offer);
    grants.Grant(dcfs::InitFlag::kPassthrough);
    return absl::StatusOr<dcfs::InitChoice>(
        {.grants = grants, .limits = {.max_stack_depth = 1}});
  };
  ASSERT_THAT(AnswerInit(device, grant), IsOk());
  ASSERT_OK_AND_ASSIGN(BackingFile kept, BackingFile::Of(device, file));
  ASSERT_OK_AND_ASSIGN(BackingFile other, BackingFile::Of(device, file));
  int32_t id = other.id();
  EXPECT_NE(id, kept.id());
  std::optional<BackingFile> moved(std::move(other));
  EXPECT_EQ(moved->id(), id);
  moved.reset();
  EXPECT_THAT(EndBackingFile(device, id), IsOkAndHolds(false));
  // Its own end then finds nothing, which only the log tells.
  EXPECT_THAT(EndBackingFile(device, kept.id()), IsOkAndHolds(true));
}

}  // namespace
}  // namespace fusewire

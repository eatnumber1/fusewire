// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The loopback file system serves its source: what is done to the mount is
// done to the source, and what changes in the source shows in the mount.

#include <asm-generic/errno.h>
#include <bits/types/sigset_t.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/falloc.h>
#include <linux/fuse.h>
#include <linux/stat.h>
// The SIG* names: include-cleaner looks for them in <signal.h>, not
// <csignal>.
// NOLINTNEXTLINE(modernize-deprecated-headers): the names' header.
#include <signal.h>
#include <sys/mman.h>
#include <sys/mount.h>  // IWYU pragma: keep (MNT_DETACH)
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/cleanup/cleanup.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/case_name.h"
#include "bedrock/testonly/files.h"
#include "bedrock/thread.h"
#include "bedrock/whole_file.h"
#include "examples/loopback/source_handles.h"
#include "fusewire/connection_end.h"
#include "fusewire/kernel_ring.h"
#include "fusewire/ring_threads.h"
#include "fusewire/testonly/fuse_read_buffer.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "test/qemu/guest/daemon_mount.h"
#include "test/qemu/guest/guest.h"
#include "test/qemu/spawn.h"

namespace loopback {
namespace {

namespace syscalls = ::bedrock::syscalls;
using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::bedrock::FileDescriptor;
using ::dcfs::DaemonMount;
using ::dcfs::ReadFileToString;
using ::dcfs::WriteFile;

class LoopbackTest : public testing::Test {
 protected:
  void SetUp() override {
    // The daemon takes a machine whose administrator turned the ring on.
    ASSERT_THAT(bedrock::WriteStringToFile(fusewire::kKernelRingSwitch, "1"),
                IsOk());
    source_ = absl::StrCat(dcfs::TestTmp(), "/", TestName(), ".source");
    mount_ = absl::StrCat(dcfs::TestTmp(), "/", TestName(), ".mount");
    ASSERT_THAT(dcfs::Mkdir(source_), IsOk());
    ASSERT_THAT(dcfs::Mkdir(mount_), IsOk());
    ASSERT_OK_AND_ASSIGN(daemon_, Start());
  }

  // The daemon must have served to the end and end well.
  void TearDown() override {
    if (daemon_ != nullptr) EXPECT_THAT(daemon_->Unmount(), IsOk());
  }

  std::string Source(std::string_view name) const {
    return absl::StrCat(source_, "/", name);
  }
  std::string Mount(std::string_view name) const {
    return absl::StrCat(mount_, "/", name);
  }
  absl::StatusOr<std::unique_ptr<DaemonMount> absl_nonnull> Start() const {
    return DaemonMount::Start({.program = "/test/data/loopback",
                               .argv = {"loopback", source_, mount_},
                               .type = "fuse.loopback",
                               .mountpoint = mount_});
  }
  // A new daemon on a new mount: neither it nor the kernel knows a file.
  void Restart() {
    ASSERT_THAT(daemon_->Unmount(), IsOk());
    ASSERT_OK_AND_ASSIGN(daemon_, Start());
  }
  // The daemon, for a test that ends it itself.
  std::unique_ptr<DaemonMount> absl_nullable TakeDaemon() {
    return std::move(daemon_);
  }

 private:
  static std::string TestName() {
    // The name of a TEST_P's case has a slash, which would be a directory.
    return absl::StrReplaceAll(
        testing::UnitTest::GetInstance()->current_test_info()->name(),
        {{"/", "_"}});
  }

  std::string source_;
  std::string mount_;
  std::unique_ptr<DaemonMount> absl_nullable daemon_;
};

TEST_F(LoopbackTest, AFileWrittenThroughTheMountIsInTheSource) {
  ASSERT_THAT(WriteFile(Mount("file"), "written"), IsOk());
  EXPECT_THAT(ReadFileToString(Source("file")), IsOkAndHolds("written"));
  EXPECT_THAT(ReadFileToString(Mount("file")), IsOkAndHolds("written"));
}

TEST_F(LoopbackTest, AChangeOfTheSourceShowsAtOnce) {
  ASSERT_THAT(WriteFile(Source("file"), "before"), IsOk());
  ASSERT_THAT(ReadFileToString(Mount("file")), IsOkAndHolds("before"));
  ASSERT_THAT(WriteFile(Source("file"), "a longer text"), IsOk());
  EXPECT_THAT(ReadFileToString(Mount("file")), IsOkAndHolds("a longer text"));
  ASSERT_THAT(syscalls::unlink(Source("file")), IsOk());
  EXPECT_THAT(syscalls::stat(Mount("file")),
              StatusIs(absl::StatusCode::kNotFound));
}

// More bytes than one READ or WRITE request carries.
TEST_F(LoopbackTest, ALargeFileKeepsEveryByte) {
  constexpr size_t kLines = 300'000;
  std::string text;
  for (size_t i = 0; i < kLines; ++i) absl::StrAppend(&text, i, "\n");
  ASSERT_THAT(WriteFile(Mount("file"), text), IsOk());
  EXPECT_THAT(ReadFileToString(Source("file")), IsOkAndHolds(text));
  EXPECT_THAT(ReadFileToString(Mount("file")), IsOkAndHolds(text));
}

// More entries than one READDIR reply carries, with names of a length at which
// a reply holds fewer of them than one getdents64 of the same size returns
// (24 bytes and the name against 20, each rounded up to 8): the next reply
// must start at the first one left out.
TEST_F(LoopbackTest, ALargeDirectoryListsEveryName) {
  constexpr int kFiles = 500;
  constexpr size_t kPadding = 198;  // and 3 digits: 201 bytes
  ASSERT_THAT(dcfs::Mkdir(Mount("dir")), IsOk());
  for (int i = 0; i < kFiles; ++i) {
    ASSERT_THAT(WriteFile(Mount(absl::StrFormat(
                    "dir/%s%03d", std::string(kPadding, 'n'), i))),
                IsOk());
  }
  EXPECT_THAT(dcfs::CompareTrees(Source("dir"), Mount("dir")), IsOk());
  ASSERT_OK_AND_ASSIGN(std::vector<std::string> names,
                       dcfs::ListDirectory(Mount("dir")));
  EXPECT_EQ(names.size(), kFiles);
}

// More files than the guest lets a process hold open (1024, or 4096 if it
// asks): the kernel remembers them all.
TEST_F(LoopbackTest, AsManyFilesAsTheKernelRemembersAreServed) {
  constexpr int kFiles = 5000;
  for (int i = 0; i < kFiles; ++i) {
    ASSERT_THAT(WriteFile(Mount(absl::StrCat(i)), ""), IsOk());
  }
  ASSERT_OK_AND_ASSIGN(std::vector<std::string> names,
                       dcfs::ListDirectory(Mount("")));
  EXPECT_EQ(names.size(), kFiles);
}

TEST_F(LoopbackTest, NamesMoveAndGo) {
  ASSERT_THAT(dcfs::Mkdir(Mount("dir")), IsOk());
  ASSERT_THAT(WriteFile(Mount("dir/old"), "kept"), IsOk());
  ASSERT_THAT(syscalls::rename(Mount("dir/old"), Mount("new")), IsOk());
  EXPECT_THAT(ReadFileToString(Source("new")), IsOkAndHolds("kept"));
  EXPECT_THAT(syscalls::rmdir(Mount("dir")), IsOk());
  EXPECT_THAT(syscalls::unlink(Mount("new")), IsOk());
  EXPECT_THAT(dcfs::ListDirectory(Source("")),
              IsOkAndHolds(testing::IsEmpty()));
}

TEST_F(LoopbackTest, AttributesAreTheSources) {
  ASSERT_THAT(WriteFile(Mount("file"), "0123456789"), IsOk());
  ASSERT_THAT(syscalls::chmod(Mount("file"), 0640), IsOk());
  ASSERT_THAT(syscalls::truncate(Mount("file"), 4), IsOk());
  constexpr timespec kTimes[] = {{.tv_sec = 1000, .tv_nsec = 1},
                                 {.tv_sec = 2000, .tv_nsec = 2}};
  ASSERT_THAT(
      syscalls::utimensat(bedrock::DirFd::kCwd, Mount("file"), kTimes, 0),
      IsOk());
  for (const std::string &path : {Source("file"), Mount("file")}) {
    SCOPED_TRACE(path);
    ASSERT_OK_AND_ASSIGN(struct stat st, syscalls::stat(path));
    EXPECT_EQ(st.st_mode, S_IFREG | 0640);
    EXPECT_EQ(st.st_size, 4);
    EXPECT_EQ(st.st_atim.tv_sec, 1000);
    EXPECT_EQ(st.st_mtim.tv_sec, 2000);
    EXPECT_EQ(st.st_mtim.tv_nsec, 2);
  }
}

TEST_F(LoopbackTest, AFileWasMadeWhenTheSourceSays) {
  ASSERT_THAT(WriteFile(Mount("file"), "x"), IsOk());
  auto birth_of = [](const std::string &path) {
    return syscalls::statx(bedrock::DirFd::kCwd, path, 0, STATX_BTIME);
  };
  ASSERT_OK_AND_ASSIGN(struct statx made, birth_of(Source("file")));
  ASSERT_NE(made.stx_mask & STATX_BTIME, 0u);
  ASSERT_OK_AND_ASSIGN(struct statx shown, birth_of(Mount("file")));
  EXPECT_NE(shown.stx_mask & STATX_BTIME, 0u);
  EXPECT_EQ(shown.stx_btime.tv_sec, made.stx_btime.tv_sec);
  EXPECT_EQ(shown.stx_btime.tv_nsec, made.stx_btime.tv_nsec);
}

// A user makes files of their own in a directory anyone can write, and is
// refused where the mode says so.
TEST_F(LoopbackTest, AUserOwnsWhatTheyMake) {
  ASSERT_THAT(dcfs::Mkdir(Mount("open")), IsOk());
  ASSERT_THAT(syscalls::chmod(Mount("open"), 0777), IsOk());
  dcfs::Identity alice = {
      .uid = dcfs::kAliceUid, .gid = dcfs::kAliceGid, .groups = {}};
  auto make_as_alice = [&](std::string_view name) {
    return dcfs::InChild(
               [&]() -> absl::StatusOr<std::string> {
                 absl::Status made = WriteFile(Mount(name), "hers");
                 if (!made.ok()) return made;
                 return "";
               },
               alice)
        .status();
  };
  EXPECT_THAT(make_as_alice("open/file"), IsOk());
  EXPECT_THAT(make_as_alice("file"),
              StatusIs(absl::StatusCode::kPermissionDenied));
  ASSERT_OK_AND_ASSIGN(struct stat st, syscalls::stat(Source("open/file")));
  EXPECT_EQ(st.st_uid, dcfs::kAliceUid);
  EXPECT_EQ(st.st_gid, dcfs::kAliceGid);
}

// A change of the contents takes setuid and setgid from a file, unless root
// makes it. The kernel leaves that to the server, and has not seen the bits
// here: they are set in the source once the file is open. No proof is possible:
// it is about what the kernel asks for.
class LoopbackSetidTest : public LoopbackTest {
 protected:
  static constexpr mode_t kWithoutSetids = 0777;
  static constexpr mode_t kSetids = S_ISUID | S_ISGID | kWithoutSetids;
  static dcfs::Identity Alice() {
    return {.uid = dcfs::kAliceUid, .gid = dcfs::kAliceGid, .groups = {}};
  }
  static dcfs::Identity Root() { return {.uid = 0, .gid = 0, .groups = {}}; }

  // The mode of a file with both after `change` by `who`.
  absl::StatusOr<mode_t> ModeAfter(
      const dcfs::Identity &who,
      absl::FunctionRef<absl::Status(const FileDescriptor &file)> change) {
    RETURN_IF_ERROR(WriteFile(Source("file"), "program"));
    ASSIGN_OR_RETURN(FileDescriptor file,
                     syscalls::open(Mount("file"), O_WRONLY));
    RETURN_IF_ERROR(syscalls::chmod(Source("file"), kSetids));
    auto as_who = [&]() -> absl::StatusOr<std::string> {
      RETURN_IF_ERROR(change(file));
      return std::string();
    };
    RETURN_IF_ERROR(dcfs::InChild(as_who, who).status());
    ASSIGN_OR_RETURN(struct stat st, syscalls::stat(Source("file")));
    return st.st_mode & ALLPERMS;
  }
};

// No proof is possible: it is about what the kernel asks for.
TEST_F(LoopbackSetidTest, AWriteByAUserTakesThemAwayByTheServer) {
  auto write = [](const FileDescriptor &file) {
    return syscalls::pwrite(file, "P", 1, 0).status();
  };
  EXPECT_THAT(ModeAfter(Alice(), write), IsOkAndHolds(kWithoutSetids));
  EXPECT_THAT(ModeAfter(Root(), write), IsOkAndHolds(kSetids));
}

// A kernel that makes the write itself goes by the mode that it has seen last.
// If it has not seen the bits, a user's write leaves them, unlike one on the
// source (DESIGN.md, "Passthrough"). No proof tried: it is what the kernel
// does.
TEST_F(LoopbackSetidTest, AWriteByAUserTakesAwayWhatTheKernelHasSeen) {
  auto write = [](const FileDescriptor &file) -> absl::Status {
    RETURN_IF_ERROR(syscalls::fstat(file).status());
    return syscalls::pwrite(file, "P", 1, 0).status();
  };
  EXPECT_THAT(ModeAfter(Alice(), write), IsOkAndHolds(kWithoutSetids));
  EXPECT_THAT(ModeAfter(Root(), write), IsOkAndHolds(kSetids));
}

TEST_F(LoopbackSetidTest, ATruncationByAUserTakesThemAway) {
  auto truncate = [](const FileDescriptor &file) {
    return syscalls::ftruncate(file, 1);
  };
  EXPECT_THAT(ModeAfter(Alice(), truncate), IsOkAndHolds(kWithoutSetids));
  EXPECT_THAT(ModeAfter(Root(), truncate), IsOkAndHolds(kSetids));
}

// The kernel asks for them to go before it allocates, once it has seen them.
TEST_F(LoopbackSetidTest, AnAllocationByAUserTakesThemAway) {
  auto allocate = [](const FileDescriptor &file) -> absl::Status {
    RETURN_IF_ERROR(syscalls::fstat(file).status());
    return syscalls::fallocate(file, 0, 0, 1);
  };
  EXPECT_THAT(ModeAfter(Alice(), allocate), IsOkAndHolds(kWithoutSetids));
  EXPECT_THAT(ModeAfter(Root(), allocate), IsOkAndHolds(kSetids));
}

// So does a write take a file's capabilities, of whoever makes it, as on the
// source (security/commoncap.c:cap_inode_killpriv, Linux v6.18). No proof is
// possible: the source's kernel takes them.
TEST_F(LoopbackTest, AWriteTakesCapabilitiesAway) {
  constexpr std::string_view kCapabilities = "security.capability";
  constexpr vfs_cap_data kNone = {.magic_etc = VFS_CAP_REVISION_2, .data = {}};
  ASSERT_THAT(WriteFile(Source("file"), "program"), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor file,
                       syscalls::open(Mount("file"), O_WRONLY));
  ASSERT_THAT(syscalls::setxattr(
                  Source("file"), kCapabilities,
                  std::bit_cast<std::array<uint8_t, sizeof(kNone)>>(kNone), 0),
              IsOk());
  ASSERT_THAT(syscalls::pwrite(file, "P", 1, 0), IsOkAndHolds(1));
  EXPECT_EQ(bedrock::StatusToErrno(
                syscalls::getxattr(Source("file"), kCapabilities, nullptr, 0)
                    .status()),
            ENODATA);
}

// A read waits for what the source has only on its disk. No proof is possible:
// the source's kernel decides whether a read fails or waits.
TEST_F(LoopbackTest, AReadWaitsForTheDisk) {
  constexpr std::string_view kText = "on the disk";
  ASSERT_THAT(WriteFile(Source("file"), kText), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor source,
                       syscalls::open(Source("file"), O_RDONLY));
  ASSERT_THAT(syscalls::fsync(source), IsOk());
  ASSERT_THAT(syscalls::posix_fadvise(source, 0, 0, POSIX_FADV_DONTNEED),
              IsOk());
  EXPECT_THAT(ReadFileToString(Mount("file")), IsOkAndHolds(kText));
}

// An open that conflicts with a lease waits for its holder, and the server goes
// on meanwhile. No proof is possible: the source's kernel decides who waits.
TEST_F(LoopbackTest, AnOpenWaitsForTheHolderOfALease) {
  ASSERT_THAT(WriteFile(Source("file"), "leased"), IsOk());
  sigset_t broken = {};
  sigaddset(&broken, SIGIO);
  ASSERT_THAT(syscalls::pthread_sigmask(SIG_BLOCK, broken), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor breaks, syscalls::signalfd(broken));
  ASSERT_OK_AND_ASSIGN(FileDescriptor holder,
                       syscalls::open(Source("file"), O_RDONLY));
  ASSERT_THAT(syscalls::fcntl<F_SETLEASE>(holder, F_RDLCK), IsOk());
  std::future<absl::Status> opened = std::async(std::launch::async, [this] {
    return syscalls::open(Mount("file"), O_WRONLY).status();
  });
  ASSERT_THAT(syscalls::poll(breaks, POLLIN, /*timeout_ms=*/-1), IsOk());
  // Each CPU's requests go to a thread of the server's, one of which has the
  // open.
  ASSERT_OK_AND_ASSIGN(std::vector<fusewire::RingThread> threads,
                       fusewire::RingThreadsHere());
  for (const fusewire::RingThread &thread : threads) {
    ASSERT_OK_AND_ASSIGN(
        bedrock::Thread asks,
        bedrock::Thread::Start(
            {.name = "asks", .affinity = fusewire::OnlyCpu(thread.cpu)},
            [this] { EXPECT_THAT(syscalls::stat(Mount("file")), IsOk()); }));
  }
  // The kernel takes the lease from who does not give it up, and then says that
  // there is none (fcntl(2), "Leases"). So this fails if the server waited.
  ASSERT_THAT(syscalls::fcntl<F_SETLEASE>(holder, F_UNLCK), IsOk());
  EXPECT_THAT(opened.get(), IsOk());
}

// A file that lost its name is still there for who has it open.
TEST_F(LoopbackTest, AnUnlinkedOpenFileStillReads) {
  constexpr std::string_view kText = "still here";
  ASSERT_THAT(WriteFile(Mount("file"), kText), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor file,
                       syscalls::open(Mount("file"), O_RDONLY));
  ASSERT_THAT(syscalls::unlink(Mount("file")), IsOk());
  std::string text(kText.size(), '\0');
  EXPECT_THAT(syscalls::pread(file, text.data(), text.size(), 0),
              IsOkAndHolds(text.size()));
  EXPECT_EQ(text, kText);
}

TEST_F(LoopbackTest, LinksLeadWhereTheSourcesDo) {
  ASSERT_THAT(WriteFile(Mount("file"), "shared"), IsOk());
  ASSERT_THAT(syscalls::linkat(bedrock::DirFd::kCwd, Mount("file"),
                               bedrock::DirFd::kCwd, Mount("hard"), 0),
              IsOk());
  ASSERT_THAT(syscalls::symlinkat("file", bedrock::DirFd::kCwd, Mount("soft")),
              IsOk());
  EXPECT_THAT(ReadFileToString(Source("hard")), IsOkAndHolds("shared"));
  EXPECT_THAT(ReadFileToString(Mount("soft")), IsOkAndHolds("shared"));
  ASSERT_OK_AND_ASSIGN(struct stat file, syscalls::stat(Mount("file")));
  ASSERT_OK_AND_ASSIGN(struct stat hard, syscalls::stat(Mount("hard")));
  EXPECT_EQ(file.st_ino, hard.st_ino);
  EXPECT_EQ(hard.st_nlink, 2);
}

TEST_F(LoopbackTest, SpecialFilesKeepTheirKindAndDevice) {
  dev_t null_device = makedev(1, 3);
  ASSERT_THAT(syscalls::mknodat(bedrock::DirFd::kCwd, Mount("null"),
                                S_IFCHR | 0600, null_device),
              IsOk());
  ASSERT_THAT(
      syscalls::mknodat(bedrock::DirFd::kCwd, Mount("pipe"), S_IFIFO | 0600, 0),
      IsOk());
  for (const std::string &path : {Source("null"), Mount("null")}) {
    SCOPED_TRACE(path);
    ASSERT_OK_AND_ASSIGN(struct stat st, syscalls::stat(path));
    EXPECT_EQ(st.st_mode, S_IFCHR | 0600);
    EXPECT_EQ(st.st_rdev, null_device);
  }
  ASSERT_OK_AND_ASSIGN(struct stat pipe, syscalls::stat(Source("pipe")));
  EXPECT_EQ(pipe.st_mode, S_IFIFO | 0600);
}

TEST_F(LoopbackTest, ExtendedAttributesAreTheSources) {
  ASSERT_THAT(WriteFile(Mount("file"), ""), IsOk());
  constexpr std::array<uint8_t, 3> kValue = {'o', 'n', 'e'};
  ASSERT_THAT(syscalls::setxattr(Mount("file"), "user.name", kValue, 0),
              IsOk());
  for (const std::string &path : {Source("file"), Mount("file")}) {
    SCOPED_TRACE(path);
    // First the sizes, which a null buffer asks for.
    EXPECT_THAT(syscalls::getxattr(path, "user.name", nullptr, 0),
                IsOkAndHolds(kValue.size()));
    EXPECT_THAT(syscalls::listxattr(path, nullptr, 0),
                IsOkAndHolds(std::string_view("user.name").size() + 1));
    constexpr size_t kRoom = 32;
    std::array<uint8_t, kRoom> value = {};
    EXPECT_THAT(
        syscalls::getxattr(path, "user.name", value.data(), value.size()),
        IsOkAndHolds(kValue.size()));
    EXPECT_THAT(std::span(value).first(kValue.size()),
                testing::ElementsAreArray(kValue));
    std::string names(kRoom, '\0');
    ASSERT_OK_AND_ASSIGN(size_t size,
                         syscalls::listxattr(path, names.data(), names.size()));
    names.resize(size);
    EXPECT_EQ(names, std::string_view("user.name\0", 10));
  }
  ASSERT_THAT(syscalls::removexattr(Mount("file"), "user.name"), IsOk());
  EXPECT_THAT(syscalls::listxattr(Source("file"), nullptr, 0), IsOkAndHolds(0));
}

// 1 MiB of nothing after the text, and the source knows it for a hole.
TEST_F(LoopbackTest, HolesAreMadeAndFound) {
  constexpr off_t kEnd = off_t{1} << 20;
  ASSERT_THAT(WriteFile(Mount("file"), "text"), IsOk());
  ASSERT_THAT(syscalls::truncate(Mount("file"), kEnd), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor file,
                       syscalls::open(Mount("file"), O_RDWR));
  // SEEK_HOLE comes from a header that only <stdio.h> would name.
  // NOLINTNEXTLINE(misc-include-cleaner)
  ASSERT_OK_AND_ASSIGN(off_t hole, syscalls::lseek(file, 0, SEEK_HOLE));
  EXPECT_LT(hole, kEnd);
  ASSERT_THAT(syscalls::fallocate(file, FALLOC_FL_KEEP_SIZE, 0, 2 * kEnd),
              IsOk());
  ASSERT_OK_AND_ASSIGN(struct stat st, syscalls::stat(Source("file")));
  EXPECT_EQ(st.st_size, kEnd);
  EXPECT_GE(st.st_blocks * 512, 2 * kEnd);
}

TEST_F(LoopbackTest, ARangeIsCopiedBetweenFiles) {
  ASSERT_THAT(WriteFile(Mount("from"), "0123456789"), IsOk());
  ASSERT_THAT(WriteFile(Mount("to"), "abcdef"), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor from,
                       syscalls::open(Mount("from"), O_RDONLY));
  ASSERT_OK_AND_ASSIGN(FileDescriptor to,
                       syscalls::open(Mount("to"), O_WRONLY));
  EXPECT_THAT(syscalls::copy_file_range(from, 2, to, 1, 3, 0), IsOkAndHolds(3));
  EXPECT_THAT(ReadFileToString(Source("to")), IsOkAndHolds("a234ef"));
}

// By the source: for a file system that copies nothing itself, the kernel would
// copy all of it with reads and writes.
TEST_F(LoopbackTest, ALongCopyIsMadeInParts) {
  constexpr off_t kPart = off_t{16} << 20;
  ASSERT_THAT(WriteFile(Mount("from"), ""), IsOk());
  ASSERT_THAT(syscalls::truncate(Mount("from"), kPart + 1), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor from,
                       syscalls::open(Mount("from"), O_RDONLY));
  ASSERT_OK_AND_ASSIGN(
      FileDescriptor to,
      syscalls::open(Mount("to"), O_CREAT | O_EXCL | O_WRONLY, 0600));
  EXPECT_THAT(syscalls::copy_file_range(from, 0, to, 0, kPart + 1, 0),
              IsOkAndHolds(kPart));
  ASSERT_OK_AND_ASSIGN(struct stat st, syscalls::stat(Source("to")));
  EXPECT_EQ(st.st_size, kPart);
}

// Threads make, link and unlink the same files at once, so that some lookup
// finds a file just as another one does, or just as the kernel forgets it,
// which it does with the files that nobody has open when its caches are
// dropped. The links go from the source: for an unlink(2) in the mount the
// kernel takes one off the count that it remembers, also when a lookup has just
// told it the new count, and link(2) of a file that it counts no links of is
// ENOENT (fs/fuse/dir.c:fuse_entry_unlinked and fs/namei.c:vfs_link, Linux
// v7.3).
TEST_F(LoopbackTest, ThreadsThatNameOneFileMeetInIt) {
  constexpr int kThreads = 8;
  constexpr int kFiles = 100;
  auto work = [this](int thread) -> absl::Status {
    for (int i = 0; i < kFiles; ++i) {
      if (thread == 0) {
        RETURN_IF_ERROR(
            bedrock::WriteStringToFile("/proc/sys/vm/drop_caches", "2"));
      }
      std::string name = Mount(absl::StrCat("file", i));
      ASSIGN_OR_RETURN(FileDescriptor file,
                       syscalls::open(name, O_CREAT | O_WRONLY, 0600));
      RETURN_IF_ERROR(syscalls::pwrite(file, "x", 1, thread).status());
      std::string link = absl::StrCat("link", thread);
      std::string own = Mount(link);
      RETURN_IF_ERROR(syscalls::linkat(bedrock::DirFd::kCwd, name,
                                       bedrock::DirFd::kCwd, own, 0));
      ASSIGN_OR_RETURN(struct stat linked, syscalls::stat(own));
      ASSIGN_OR_RETURN(struct stat opened, syscalls::fstat(file));
      if (linked.st_ino != opened.st_ino) {
        return bedrock::InternalErrorBuilder() << own << " is another file";
      }
      RETURN_IF_ERROR(syscalls::unlink(Source(link)));
    }
    return absl::OkStatus();
  };
  std::vector<std::future<absl::Status>> threads;
  threads.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    threads.push_back(std::async(std::launch::async, work, i));
  }
  for (std::future<absl::Status> &thread : threads) {
    EXPECT_THAT(thread.get(), IsOk());
  }
  for (int i = 0; i < kFiles; ++i) {
    std::string name = Source(absl::StrCat("file", i));
    EXPECT_THAT(ReadFileToString(name),
                IsOkAndHolds(std::string(kThreads, 'x')));
    ASSERT_OK_AND_ASSIGN(struct stat st, syscalls::stat(name));
    EXPECT_EQ(st.st_nlink, 1);
  }
}

TEST_F(LoopbackTest, AFileWithoutANameCanGetOne) {
  ASSERT_OK_AND_ASSIGN(FileDescriptor file,
                       syscalls::open(Mount(""), O_TMPFILE | O_RDWR, 0600));
  ASSERT_THAT(syscalls::pwrite(file, "named", 5, 0), IsOkAndHolds(5));
  ASSERT_THAT(syscalls::linkat(file, "", bedrock::DirFd::kCwd, Mount("file"),
                               AT_EMPTY_PATH),
              IsOk());
  EXPECT_THAT(ReadFileToString(Source("file")), IsOkAndHolds("named"));
}

// The buffers that the daemon reads into and writes from are its own, and not
// aligned.
TEST_F(LoopbackTest, AnAlignedBlockIsReadAndWrittenDirectly) {
  constexpr size_t kBlock = 4096;
  alignas(kBlock) std::array<char, kBlock> written = {};
  written.fill('w');
  alignas(kBlock) std::array<char, kBlock> read = {};
  for (std::string_view how : {"created", "opened"}) {
    SCOPED_TRACE(how);
    int create = how == "created" ? O_CREAT | O_EXCL : 0;
    ASSERT_OK_AND_ASSIGN(
        FileDescriptor file,
        syscalls::open(Mount("file"), O_RDWR | O_DIRECT | create, 0600));
    EXPECT_THAT(syscalls::pwrite(file, written.data(), kBlock, 0),
                IsOkAndHolds(kBlock));
    EXPECT_THAT(syscalls::pread(file, read.data(), kBlock, 0),
                IsOkAndHolds(kBlock));
    EXPECT_EQ(read, written);
  }
}

// The kernel says where each write goes, one through a mapping too, which an
// O_APPEND of the caller's file has no say in (open(2)).
TEST_F(LoopbackTest, AMappingOfAFileOpenedToAppendWritesInPlace) {
  ASSERT_THAT(WriteFile(Source("file"), "before"), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor file,
                       syscalls::open(Mount("file"), O_RDWR | O_APPEND));
  ASSERT_OK_AND_ASSIGN(
      void *mapped,
      syscalls::mmap(nullptr, 6, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0));
  absl::Cleanup unmap = [mapped] {
    EXPECT_THAT(syscalls::munmap(mapped, 6), IsOk());
  };
  std::ranges::copy(std::string_view("mapped"), static_cast<char *>(mapped));
  ASSERT_THAT(syscalls::msync(mapped, 6, MS_SYNC), IsOk());
  EXPECT_THAT(ReadFileToString(Source("file")), IsOkAndHolds("mapped"));
  ASSERT_THAT(syscalls::pwrite(file, "+end", 4, 0), IsOkAndHolds(4));
  EXPECT_THAT(ReadFileToString(Source("file")), IsOkAndHolds("mapped+end"));
}

// The end of the mapping would write it back too (fs/fuse/file.c:
// fuse_vma_close, Linux v6.18), so the mapping is still there.
TEST_F(LoopbackTest, ACloseWritesBackWhatAMappingChanged) {
  ASSERT_THAT(WriteFile(Source("file"), "before"), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor file,
                       syscalls::open(Mount("file"), O_RDWR));
  ASSERT_OK_AND_ASSIGN(
      void *mapped,
      syscalls::mmap(nullptr, 6, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0));
  absl::Cleanup unmap = [mapped] {
    EXPECT_THAT(syscalls::munmap(mapped, 6), IsOk());
  };
  std::ranges::copy(std::string_view("mapped"), static_cast<char *>(mapped));
  ASSERT_THAT(file.Close(), IsOk());
  EXPECT_THAT(ReadFileToString(Source("file")), IsOkAndHolds("mapped"));
}

TEST_F(LoopbackTest, ADirectoryIsSynchronized) {
  ASSERT_OK_AND_ASSIGN(FileDescriptor directory,
                       syscalls::open(Mount(""), O_RDONLY | O_DIRECTORY));
  EXPECT_THAT(syscalls::fsync(directory), IsOk());
}

// Opens the object of `handle` on the mount that `directory` is of.
absl::StatusOr<FileDescriptor> OpenHandle(const FileHandle &handle,
                                          const std::string &directory,
                                          int flags = O_RDONLY) {
  ASSIGN_OR_RETURN(FileDescriptor mount,
                   syscalls::open(directory, O_RDONLY | O_DIRECTORY));
  return handle.Open(mount, flags);
}

TEST_F(LoopbackTest, AHandleOutlivesTheMountAndTheDaemon) {
  ASSERT_THAT(dcfs::Mkdir(Mount("one")), IsOk());
  ASSERT_THAT(dcfs::Mkdir(Mount("one/two")), IsOk());
  ASSERT_THAT(WriteFile(Mount("one/two/file"), "found"), IsOk());
  ASSERT_OK_AND_ASSIGN(FileHandle file, FileHandle::Of(bedrock::DirFd::kCwd,
                                                       Mount("one/two/file")));
  ASSERT_OK_AND_ASSIGN(FileHandle directory,
                       FileHandle::Of(bedrock::DirFd::kCwd, Mount("one/two")));
  Restart();

  ASSERT_OK_AND_ASSIGN(FileDescriptor found, OpenHandle(file, Mount("")));
  EXPECT_THAT(ReadFileToString(bedrock::ProcFdPath(found)),
              IsOkAndHolds("found"));
  // The kernel asks what is above a directory, up to the root.
  ASSERT_OK_AND_ASSIGN(found, OpenHandle(directory, Mount("")));
  EXPECT_THAT(syscalls::readlink(bedrock::ProcFdPath(found)),
              IsOkAndHolds(Mount("one/two")));
}

TEST_F(LoopbackTest, AHandleOfADeletedFileOpensNothing) {
  ASSERT_THAT(WriteFile(Mount("file"), ""), IsOk());
  ASSERT_OK_AND_ASSIGN(struct stat deleted, syscalls::stat(Mount("file")));
  ASSERT_OK_AND_ASSIGN(FileHandle handle,
                       FileHandle::Of(bedrock::DirFd::kCwd, Mount("file")));
  Restart();
  ASSERT_THAT(syscalls::unlink(Source("file")), IsOk());
  EXPECT_EQ(dcfs::CarriedErrno(OpenHandle(handle, Mount("")).status()), ESTALE);
  // Nor the next file, which ext4 gives the same inode number.
  ASSERT_THAT(WriteFile(Source("next"), ""), IsOk());
  ASSERT_OK_AND_ASSIGN(struct stat next, syscalls::stat(Source("next")));
  ASSERT_EQ(next.st_ino, deleted.st_ino);
  EXPECT_EQ(dcfs::CarriedErrno(OpenHandle(handle, Mount("")).status()), ESTALE);
}

// A file system mounted below the source has no numbers that last, so a later
// daemon must not take a handle of an earlier one for another file.
TEST_F(LoopbackTest, AHandleOnAMountBelowTheSourceNamesNoOtherFileLater) {
  ASSERT_THAT(dcfs::Mkdir(Source("below")), IsOk());
  ASSERT_THAT(syscalls::mount("tmpfs", Source("below"), "tmpfs", 0, nullptr),
              IsOk());
  absl::Cleanup unmount = [&] {
    EXPECT_THAT(syscalls::umount2(Source("below"), MNT_DETACH), IsOk());
  };
  ASSERT_THAT(WriteFile(Source("below/first"), "first"), IsOk());
  ASSERT_THAT(WriteFile(Source("below/second"), "second"), IsOk());
  ASSERT_OK_AND_ASSIGN(FileHandle first, FileHandle::Of(bedrock::DirFd::kCwd,
                                                        Mount("below/first")));
  Restart();

  // Both daemons were asked for `below` and then for one file. The descriptor
  // keeps the kernel's knowledge of the second.
  ASSERT_OK_AND_ASSIGN(FileDescriptor second,
                       syscalls::open(Mount("below/second"), O_RDONLY));
  EXPECT_EQ(dcfs::CarriedErrno(OpenHandle(first, Mount("")).status()), ESTALE);
}

// The directory above the source has a handle that anyone can make up.
TEST_F(LoopbackTest, AHandleOfADirectoryOutsideTheSourceOpensNothing) {
  ASSERT_OK_AND_ASSIGN(FileDescriptor above,
                       syscalls::open(Source(".."), O_RDONLY | O_DIRECTORY));
  ASSERT_OK_AND_ASSIGN(struct stat st, syscalls::fstat(above));
  ASSERT_OK_AND_ASSIGN(uint32_t generation, SourceHandles::Generation(above));
  // The kernel's handle of a FUSE file is the node id's high and low word and
  // the generation (Linux 6.18 fs/fuse/inode.c, fuse_encode_fh).
  struct Words {
    uint32_t node_high = 0;
    uint32_t node_low = 0;
    uint32_t generation = 0;
  };
  constexpr int kNodeAndGeneration = 0x81;  // FILEID_INO64_GEN
  auto bytes = std::bit_cast<std::array<uint8_t, sizeof(Words)>>(Words{
      .node_low = static_cast<uint32_t>(st.st_ino), .generation = generation});
  FileHandle handle = {.type = kNodeAndGeneration,
                       .bytes = {bytes.begin(), bytes.end()}};
  EXPECT_EQ(dcfs::CarriedErrno(
                OpenHandle(handle, Mount(""), O_RDONLY | O_DIRECTORY).status()),
            ESTALE);
}

TEST_F(LoopbackTest, ATerminationSignalTakesTheMountAway) {
  ASSERT_THAT(WriteFile(Mount("file"), "kept"), IsOk());
  std::unique_ptr<DaemonMount> daemon = TakeDaemon();
  ASSERT_OK_AND_ASSIGN(pid_t pid, daemon->Running());
  ASSERT_THAT(syscalls::kill(pid, SIGTERM), IsOk());
  EXPECT_THAT(daemon->Reap(), IsOkAndHolds(0));
  EXPECT_THAT(ReadFileToString(Mount("file")),
              StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(ReadFileToString(Source("file")), IsOkAndHolds("kept"));
}

// The mount has ended, and another is in its place before the daemon has seen
// that. A termination signal comes too, or none.
class LoopbackReplacedTest
    : public LoopbackTest,
      public testing::WithParamInterface<bedrock::NamedInput<bool>> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(LoopbackReplacedTest, Stays) {
  std::unique_ptr<DaemonMount> daemon = TakeDaemon();
  ASSERT_OK_AND_ASSIGN(pid_t pid, daemon->Running());
  ASSERT_THAT(daemon->Stop(), IsOk());
  ASSERT_THAT(syscalls::umount2(Mount(""), 0), IsOk());
  ASSERT_THAT(syscalls::mount("tmpfs", Mount(""), "tmpfs", 0, nullptr), IsOk());
  absl::Cleanup unmount = [this] {
    EXPECT_THAT(syscalls::umount2(Mount(""), 0), IsOk());
  };
  ASSERT_THAT(WriteFile(Mount("file"), "another's"), IsOk());
  if (GetParam().input) ASSERT_THAT(syscalls::kill(pid, SIGTERM), IsOk());
  ASSERT_THAT(daemon->Continue(), IsOk());
  EXPECT_THAT(daemon->Reap(), IsOkAndHolds(0));
  EXPECT_THAT(ReadFileToString(Mount("file")), IsOkAndHolds("another's"));
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Cases, LoopbackReplacedTest,
    testing::Values(bedrock::NamedInput<bool>{"AnothersMountStays", false},
                    bedrock::NamedInput<bool>{"AnothersMountStaysAfterASignal",
                                              true}),
    bedrock::CaseName());

// No proof tried: it is the kernel that reads and writes.
TEST_F(LoopbackTest, AnOpenFileIsReadAndWrittenWithoutTheServer) {
  std::unique_ptr<DaemonMount> daemon = TakeDaemon();
  ASSERT_THAT(WriteFile(Source("file"), "before"), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor open,
                       syscalls::open(Mount("file"), O_RDWR));
  EXPECT_THAT(syscalls::umount2(Mount(""), MNT_FORCE),
              StatusIs(testing::_, testing::HasSubstr("busy")));
  ASSERT_THAT(daemon->Reap(), IsOkAndHolds(0));
  std::string text(std::string_view("before").size(), '\0');
  EXPECT_THAT(syscalls::pread(open, text.data(), text.size(), 0),
              IsOkAndHolds(text.size()));
  EXPECT_EQ(text, "before");
  constexpr std::string_view kAfter = "after";
  EXPECT_THAT(syscalls::pwrite(open, kAfter.data(), kAfter.size(), 0),
              IsOkAndHolds(kAfter.size()));
  EXPECT_THAT(ReadFileToString(Source("file")), IsOkAndHolds("aftere"));
}

// The kernel takes no backing file that is itself on a stacked file system
// (fs/fuse/backing.c:fuse_backing_open, Linux v6.18). No proof tried: it is the
// kernel that refuses.
TEST_F(LoopbackTest, AFileThatTheKernelDoesNotTakeIsLeftToTheServer) {
  for (std::string_view name : {"lower", "upper", "work", "stacked"}) {
    ASSERT_THAT(dcfs::Mkdir(Source(name)), IsOk());
  }
  std::string options =
      absl::StrCat("lowerdir=", Source("lower"), ",upperdir=", Source("upper"),
                   ",workdir=", Source("work"));
  ASSERT_THAT(syscalls::mount("overlay", Source("stacked"), "overlay", 0,
                              options.c_str()),
              IsOk());
  absl::Cleanup unmount = [&] {
    EXPECT_THAT(syscalls::umount2(Source("stacked"), MNT_DETACH), IsOk());
  };
  ASSERT_THAT(WriteFile(Mount("stacked/file"), "written"), IsOk());
  EXPECT_THAT(ReadFileToString(Source("stacked/file")),
              IsOkAndHolds("written"));
  EXPECT_THAT(ReadFileToString(Mount("stacked/file")), IsOkAndHolds("written"));
}

// `umount -f` of a busy mount ends the connection, and leaves the mount.
TEST_F(LoopbackTest, AMountThatIsServedNoLongerIsTakenAway) {
  std::unique_ptr<DaemonMount> daemon = TakeDaemon();
  ASSERT_OK_AND_ASSIGN(FileDescriptor open,
                       syscalls::open(Mount("file"), O_CREAT | O_WRONLY, 0600));
  EXPECT_THAT(syscalls::umount2(Mount(""), MNT_FORCE),
              StatusIs(testing::_, testing::HasSubstr("busy")));
  EXPECT_THAT(daemon->Reap(), IsOkAndHolds(0));
  EXPECT_THAT(syscalls::stat(Mount("file")),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(LoopbackTest, AnAbsentSourceIsRefusedByName) {
  std::string elsewhere = Source("elsewhere");
  ASSERT_THAT(dcfs::Mkdir(elsewhere), IsOk());
  EXPECT_THAT(
      DaemonMount::Start({.program = "/test/data/loopback",
                          .argv = {"loopback", Source("absent"), elsewhere},
                          .type = "fuse.loopback",
                          .mountpoint = elsewhere}),
      StatusIs(testing::_, testing::HasSubstr("absent")));
}

// Only the administrator turns the ring on, for the whole machine.
TEST_F(LoopbackTest, WithoutTheKernelsRingNothingIsMounted) {
  ASSERT_THAT(bedrock::WriteStringToFile(fusewire::kKernelRingSwitch, "0"),
              IsOk());
  std::string elsewhere = Source("elsewhere");
  ASSERT_THAT(dcfs::Mkdir(elsewhere), IsOk());
  EXPECT_THAT(DaemonMount::Start({.program = "/test/data/loopback",
                                  .argv = {"loopback", Source(""), elsewhere},
                                  .type = "fuse.loopback",
                                  .mountpoint = elsewhere}),
              StatusIs(testing::_, testing::HasSubstr("enable_uring")));
}

// The line of `mountpoint` in the mount table, in fstab(5)'s form.
absl::StatusOr<std::string> MountLine(std::string_view mountpoint) {
  ASSIGN_OR_RETURN(std::string table, ReadFileToString("/proc/self/mounts"));
  for (std::string_view line : absl::StrSplit(table, '\n')) {
    if (absl::StrContains(line, absl::StrCat(" ", mountpoint, " "))) {
      return std::string(line);
    }
  }
  return bedrock::NotFoundErrorBuilder() << "no mount at " << mountpoint;
}

// The program as mount(8) calls it. Spawn reads the output to its end, so a
// daemon that kept the stream would hang the test.
absl::StatusOr<dcfs::SpawnResult> MountHelper(std::vector<std::string> args,
                                              std::string_view directory = {}) {
  args.insert(args.begin(), "mount.fuse.loopback");
  return dcfs::Spawn("/test/data/loopback", args, {.directory = directory});
}

TEST_F(LoopbackTest, TheMountHelperReturnsAndTheMountIsServed) {
  std::string mountpoint = Source("mountpoint");
  std::string served = Source("served");
  ASSERT_THAT(dcfs::Mkdir(mountpoint), IsOk());
  ASSERT_THAT(dcfs::Mkdir(served), IsOk());
  ASSERT_THAT(WriteFile(absl::StrCat(served, "/file"), "served"), IsOk());

  ASSERT_OK_AND_ASSIGN(
      dcfs::SpawnResult result,
      MountHelper({"a_name", mountpoint, "-t", "fuse.loopback", "-o",
                   absl::StrCat("rw,noatime,source=", served), "-o",
                   "nosuid"}));
  ASSERT_EQ(result.wait_status, 0) << result.output;
  EXPECT_THAT(result.output, testing::IsEmpty());
  absl::Cleanup unmount = [&] {
    EXPECT_THAT(syscalls::umount2(mountpoint, 0), IsOk());
  };
  EXPECT_THAT(ReadFileToString(absl::StrCat(mountpoint, "/file")),
              IsOkAndHolds("served"));
  EXPECT_THAT(
      MountLine(mountpoint),
      IsOkAndHolds(testing::StartsWith(absl::StrCat(
          "a_name ", mountpoint, " fuse.loopback rw,nosuid,noatime,"))));

  // As mount(8) asks for it: with the options that the mount table shows.
  ASSERT_OK_AND_ASSIGN(
      result, MountHelper({"a_name", mountpoint, "-o",
                           "rw,nosuid,noatime,user_id=0,group_id=0,default_"
                           "permissions,allow_other,remount,ro"}));
  ASSERT_EQ(result.wait_status, 0) << result.output;
  EXPECT_THAT(result.output, testing::IsEmpty());
  EXPECT_THAT(WriteFile(absl::StrCat(mountpoint, "/new"), ""),
              StatusIs(testing::_, testing::HasSubstr("Read-only")));
}

TEST_F(LoopbackTest, TheMountHelperLeavesTheDirectoryItIsCalledIn) {
  std::string mountpoint = Source("mountpoint");
  std::string directory = Source("directory");
  ASSERT_THAT(dcfs::Mkdir(mountpoint), IsOk());
  ASSERT_THAT(dcfs::Mkdir(directory), IsOk());
  ASSERT_THAT(syscalls::mount("tmpfs", directory, "tmpfs", 0, nullptr), IsOk());
  ASSERT_OK_AND_ASSIGN(dcfs::SpawnResult result,
                       MountHelper({Source(""), mountpoint}, directory));
  ASSERT_EQ(result.wait_status, 0) << result.output;
  absl::Cleanup unmount = [&] {
    EXPECT_THAT(syscalls::umount2(mountpoint, 0), IsOk());
  };
  EXPECT_THAT(syscalls::umount2(directory, 0), IsOk());
}

TEST_F(LoopbackTest, TheMountHelperSaysWhatItCannotDo) {
  std::string mountpoint = Source("mountpoint");
  ASSERT_THAT(dcfs::Mkdir(mountpoint), IsOk());
  struct Refusal {
    std::vector<std::string> args;
    std::string_view message;
  };
  std::vector<Refusal> refusals = {
      {.args = {Source("absent"), mountpoint}, .message = "No such file"},
      // The child finds that out, which mounts.
      {.args = {Source(""), Source("absent")}, .message = "No such file"},
      {.args = {Source(""), mountpoint, "-o", "ro,quota"},
       .message = "no such option: quota"},
      {.args = {Source(""), mountpoint, "-f"},
       .message = "unknown argument -f"},
      {.args = {Source(""), mountpoint, "-o"},
       .message = "unknown argument -o"},
      {.args = {Source(""), "mountpoint"}, .message = "not absolute"},
      {.args = {mountpoint}, .message = "usage:"}};
  for (const auto &[args, message] : refusals) {
    ASSERT_OK_AND_ASSIGN(dcfs::SpawnResult result, MountHelper(args));
    EXPECT_NE(result.wait_status, 0);
    EXPECT_THAT(result.output, testing::HasSubstr(message));
  }
  EXPECT_THAT(MountLine(mountpoint), StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(LoopbackTest, TheProgramWithoutAMountPointSaysHowToCallIt) {
  std::vector<std::string> args = {"loopback", Source("")};
  ASSERT_OK_AND_ASSIGN(dcfs::SpawnResult result,
                       dcfs::Spawn("/test/data/loopback", args));
  EXPECT_NE(result.wait_status, 0);
  EXPECT_THAT(result.output, testing::HasSubstr("usage:"));
}

// A default ACL gives a new file its mode, and the umask has no say in it
// (acl(5), "Object creation and default ACLs"); without one the umask has.
TEST_F(LoopbackTest, ADefaultAclOverrulesTheUmask) {
  // The ACL of version 2: user::rw-, group::rw-, other::rw-.
  constexpr std::array<uint8_t, 28> kReadWriteForAll = {
      2,    0, 0, 0,                          //
      0x01, 0, 6, 0, 0xff, 0xff, 0xff, 0xff,  //
      0x04, 0, 6, 0, 0xff, 0xff, 0xff, 0xff,  //
      0x20, 0, 6, 0, 0xff, 0xff, 0xff, 0xff};
  ASSERT_THAT(dcfs::Mkdir(Mount("plain")), IsOk());
  ASSERT_THAT(dcfs::Mkdir(Mount("acl")), IsOk());
  ASSERT_THAT(syscalls::setxattr(Mount("acl"), "system.posix_acl_default",
                                 kReadWriteForAll, 0),
              IsOk());
  constexpr mode_t kUmask = 027;
  mode_t before = syscalls::umask(kUmask);
  absl::Cleanup restore = [before] { syscalls::umask(before); };
  constexpr int kNew = O_CREAT | O_EXCL | O_WRONLY;
  ASSERT_THAT(syscalls::open(Mount("plain/file"), kNew, 0666), IsOk());
  ASSERT_THAT(syscalls::open(Mount("acl/file"), kNew, 0666), IsOk());
  ASSERT_OK_AND_ASSIGN(struct stat plain, syscalls::stat(Source("plain/file")));
  EXPECT_EQ(plain.st_mode, S_IFREG | 0640);
  ASSERT_OK_AND_ASSIGN(struct stat acl, syscalls::stat(Source("acl/file")));
  EXPECT_EQ(acl.st_mode, S_IFREG | 0666);
}

// A FUSE file system of one file, whose FLUSH answers `flush_error`. The
// loopback serves it as a directory of the source, so a close through the
// mount is a close of this file system. No proof is possible: the source's
// kernel decides what close(2) returns.
class FlushSource {
 public:
  static absl::StatusOr<std::unique_ptr<FlushSource>> Mount(
      std::string mountpoint, int flush_error) {
    RETURN_IF_ERROR(dcfs::Mkdir(mountpoint));
    ASSIGN_OR_RETURN(FileDescriptor device,
                     syscalls::open("/dev/fuse", O_RDWR));
    std::string data = absl::StrCat(dcfs::FuseMountData(device),
                                    ",default_permissions,allow_other");
    RETURN_IF_ERROR(syscalls::mount("flush-source", mountpoint, "fuse", 0,
                                    data.c_str()));
    ASSIGN_OR_RETURN(
        dcfs::FuseReadBuffer buffer,
        dcfs::FuseReadBuffer::OfSize(sizeof(fuse_in_header) +
                                     sizeof(fuse_write_in) +
                                     FUSE_MIN_READ_BUFFER));
    std::unique_ptr<FlushSource> source(
        new FlushSource(std::move(mountpoint), std::move(device),
                        std::move(buffer), flush_error));
    // Asks the server, which runs by now.
    ASSIGN_OR_RETURN(struct stat root, syscalls::stat(source->mountpoint_));
    ASSIGN_OR_RETURN(source->abort_,
                     fusewire::ConnectionAbort::Open(minor(root.st_dev)));
    return source;
  }

  FlushSource(const FlushSource &) = delete;
  FlushSource &operator=(const FlushSource &) = delete;
  FlushSource(FlushSource &&) = delete;
  FlushSource &operator=(FlushSource &&) = delete;
  ~FlushSource() {
    // Loopback keeps an O_PATH of each source node (source_nodes.h), so an
    // umount does not end the connection. Closing the device does not either:
    // the read that waits in Serve keeps it open.
    stopping_ = true;
    if (abort_.has_value()) EXPECT_THAT(abort_->Abort(), IsOk());
    EXPECT_THAT(syscalls::umount2(mountpoint_, MNT_DETACH), IsOk());
    serving_.join();
  }

 private:
  static constexpr uint64_t kFileNode = 2;
  static constexpr std::string_view kText = "kept";
  static constexpr uint32_t kMaxWrite = 4096;
  static constexpr blksize_t kBlksize = 4096;
  static constexpr mode_t kDirMode = S_IFDIR | 0755;
  static constexpr mode_t kFileMode = S_IFREG | 0644;
  static constexpr nlink_t kDirLinks = 2;
  static constexpr nlink_t kFileLinks = 1;

  FlushSource(std::string mountpoint, FileDescriptor device,
              dcfs::FuseReadBuffer buffer, int flush_error)
      : mountpoint_(std::move(mountpoint)),
        device_(std::move(device)),
        buffer_(std::move(buffer)),
        flush_error_(flush_error),
        serving_([this] { Serve(); }) {}

  template <typename T>
  static T BodyAs(std::span<const char> body) {
    std::array<char, sizeof(T)> raw = {};
    std::ranges::copy(body.first(std::min(sizeof(T), body.size())),
                      raw.begin());
    return std::bit_cast<T>(raw);
  }

  static fuse_attr AttrOf(uint64_t node) {
    fuse_attr attr = {};
    attr.ino = node;
    attr.nlink = node == FUSE_ROOT_ID ? kDirLinks : kFileLinks;
    attr.mode = node == FUSE_ROOT_ID ? kDirMode : kFileMode;
    attr.size = node == FUSE_ROOT_ID ? 0 : static_cast<off_t>(kText.size());
    attr.blksize = kBlksize;
    return attr;
  }

  void Serve() {
    while (true) {
      absl::StatusOr<std::span<const char>> message = buffer_.Read(device_);
      if (!message.ok()) {
        EXPECT_TRUE(stopping_) << message.status();
        return;
      }
      Answer(BodyAs<fuse_in_header>(*message),
             message->subspan(sizeof(fuse_in_header)));
    }
  }

  void Answer(const fuse_in_header &header, std::span<const char> body) {
    switch (header.opcode) {
      case FUSE_INIT: {
        fuse_init_in in = BodyAs<fuse_init_in>(body);
        fuse_init_out out = {};
        out.major = FUSE_KERNEL_VERSION;
        out.minor = std::min<uint32_t>(in.minor, FUSE_KERNEL_MINOR_VERSION);
        out.max_readahead = in.max_readahead;
        out.max_write = kMaxWrite;
        Reply(header, out);
        return;
      }
      case FUSE_LOOKUP: {
        std::string_view name(body.data(), body.size());
        name = name.substr(0, name.find('\0'));
        if (header.nodeid != FUSE_ROOT_ID || name != "file") {
          Send(header, ENOENT, "");
          return;
        }
        fuse_entry_out out = {};
        out.nodeid = kFileNode;
        out.generation = 1;
        out.attr = AttrOf(kFileNode);
        Reply(header, out);
        return;
      }
      case FUSE_GETATTR: {
        fuse_attr_out out = {};
        out.attr = AttrOf(header.nodeid);
        Reply(header, out);
        return;
      }
      case FUSE_OPEN:
      case FUSE_OPENDIR:
        Reply(header, fuse_open_out{});
        return;
      case FUSE_READ: {
        fuse_read_in in = BodyAs<fuse_read_in>(body);
        std::string_view text = kText;
        if (in.offset >= text.size()) {
          Send(header, 0, "");
          return;
        }
        text = text.substr(in.offset);
        if (text.size() > in.size) text = text.substr(0, in.size);
        Send(header, 0, text);
        return;
      }
      case FUSE_FLUSH:
        Send(header, flush_error_, "");
        return;
      case FUSE_RELEASE:
      case FUSE_RELEASEDIR:
      case FUSE_DESTROY:
        Send(header, 0, "");
        return;
      case FUSE_FORGET:
      case FUSE_BATCH_FORGET:
        return;
      default:
        Send(header, ENOSYS, "");
        return;
    }
  }

  template <typename T>
  void Reply(const fuse_in_header &header, const T &out) {
    auto raw = std::bit_cast<std::array<char, sizeof(T)>>(out);
    Send(header, 0, std::string_view(raw.data(), raw.size()));
  }
  void Send(const fuse_in_header &header, int error, std::string_view body) {
    fuse_out_header reply = {};
    reply.len = static_cast<uint32_t>(sizeof(reply) + body.size());
    reply.error = -error;
    reply.unique = header.unique;
    auto raw = std::bit_cast<std::array<char, sizeof(reply)>>(reply);
    std::string bytes =
        absl::StrCat(std::string_view(raw.data(), raw.size()), body);
    absl::StatusOr<size_t> written =
        syscalls::write(device_, bytes.data(), bytes.size());
    if (!written.ok() && stopping_) return;
    EXPECT_THAT(written, IsOkAndHolds(bytes.size()));
  }

  const std::string mountpoint_;
  const FileDescriptor device_;
  dcfs::FuseReadBuffer buffer_;
  const int flush_error_;
  std::atomic<bool> stopping_{false};
  std::optional<fusewire::ConnectionAbort> abort_;
  std::thread serving_;
};

// A source whose FLUSH fails. Loopback's Flush closes a copy of the source's
// descriptor, so close(2) through the mount gives that error.
// No proof tried: the source's kernel decides what close(2) returns.
TEST_F(LoopbackTest, ACloseGivesTheSourcesError) {
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<FlushSource> source,
                       FlushSource::Mount(Source("fails"), EDQUOT));
  ASSERT_OK_AND_ASSIGN(FileDescriptor file,
                       syscalls::open(Mount("fails/file"), O_RDONLY));
  EXPECT_EQ(bedrock::StatusToErrno(file.Close()), EDQUOT);
}

// FLUSH comes for each close(2), also while a dup still has the file
// (fs/open.c:filp_flush, Linux v6.18). Closing the source's own descriptor
// there would make the later read fail.
// No proof tried: it is about what the kernel asks at each close.
TEST_F(LoopbackTest, ADupStillReadsAfterTheFirstClose) {
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<FlushSource> source,
                       FlushSource::Mount(Source("dups"), 0));
  ASSERT_OK_AND_ASSIGN(FileDescriptor file,
                       syscalls::open(Mount("dups/file"), O_RDONLY));
  ASSERT_OK_AND_ASSIGN(FileDescriptor copy, syscalls::dup(file));
  ASSERT_THAT(file.Close(), IsOk());
  std::string text(std::string_view("kept").size(), '\0');
  EXPECT_THAT(syscalls::pread(copy, text.data(), text.size(), 0),
              IsOkAndHolds(text.size()));
  EXPECT_EQ(text, "kept");
}

}  // namespace
}  // namespace loopback

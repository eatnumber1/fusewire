// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What docs/tutorial.md says that its file system does. No proof: each test is
// about the kernel's client and a whole program, which crux-llvm cannot run.

#include <fcntl.h>
#include <linux/limits.h>
#include <linux/stat.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <cerrno>
#include <memory>
#include <string>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "bedrock/whole_file.h"
#include "fusewire/kernel_ring.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "test/qemu/guest/daemon_mount.h"
#include "test/qemu/guest/guest.h"

namespace hello {
namespace {

namespace syscalls = ::bedrock::syscalls;
using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;

class HelloTest : public testing::Test {
 protected:
  void SetUp() override {
    // The administrator's part.
    ASSERT_THAT(bedrock::WriteStringToFile(fusewire::kKernelRingSwitch, "1"),
                IsOk());
    ASSERT_THAT(dcfs::Mkdir(mount_), IsOk());
    ASSERT_OK_AND_ASSIGN(
        daemon_, dcfs::DaemonMount::Start({.program = "/test/data/hello",
                                           .argv = {"hello", mount_},
                                           .type = "fuse.hello",
                                           .mountpoint = mount_}));
  }
  // The program must have served to the end and end well.
  void TearDown() override {
    if (daemon_ != nullptr) EXPECT_THAT(daemon_->Unmount(), IsOk());
    EXPECT_THAT(syscalls::rmdir(mount_), IsOk());
  }

  const std::string mount_ = absl::StrCat(dcfs::TestTmp(), "/hello");
  const std::string greeting_ = absl::StrCat(mount_, "/greeting");

 private:
  std::unique_ptr<dcfs::DaemonMount> absl_nullable daemon_;
};

TEST_F(HelloTest, TheDirectoryHasTheGreeting) {
  EXPECT_THAT(dcfs::ListDirectory(mount_),
              IsOkAndHolds(ElementsAre("greeting")));
  EXPECT_THAT(dcfs::ReadFileToString(greeting_),
              IsOkAndHolds("Hello, world!\n"));
  ASSERT_OK_AND_ASSIGN(struct stat st, syscalls::stat(greeting_));
  EXPECT_EQ(st.st_mode, S_IFREG | 0444);
}

TEST_F(HelloTest, NobodyKnowsWhenTheGreetingWasMade) {
  ASSERT_OK_AND_ASSIGN(struct statx shown,
                       syscalls::statx(bedrock::DirFd::kCwd, greeting_, 0,
                                       STATX_BASIC_STATS | STATX_BTIME));
  EXPECT_EQ(shown.stx_mode, S_IFREG | 0444);
  EXPECT_EQ(shown.stx_mask & STATX_BTIME, 0u);
}

TEST_F(HelloTest, NoOtherNameIsThere) {
  EXPECT_THAT(syscalls::stat(absl::StrCat(mount_, "/other")),
              StatusIs(absl::StatusCode::kNotFound));
}

// The file system has neither an lseek nor a statfs.
TEST_F(HelloTest, TheKernelDoesWithoutWhatIsNotServed) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor file,
                       syscalls::open(greeting_, O_RDONLY));
  ASSERT_OK_AND_ASSIGN(struct stat st, syscalls::stat(greeting_));
  // Its only hole is at its end.
  EXPECT_THAT(syscalls::lseek(file, 0, SEEK_HOLE), IsOkAndHolds(st.st_size));
  ASSERT_OK_AND_ASSIGN(struct statvfs stats, syscalls::fstatvfs(file));
  EXPECT_EQ(stats.f_namemax, NAME_MAX);
}

// The kernel refuses these itself.
TEST_F(HelloTest, NothingCanBeChanged) {
  for (const absl::Status &refused :
       {syscalls::unlink(greeting_), syscalls::chmod(greeting_, 0600),
        syscalls::open(greeting_, O_WRONLY).status()}) {
    EXPECT_EQ(bedrock::StatusToErrno(refused), EROFS) << refused;
  }
}

}  // namespace
}  // namespace hello

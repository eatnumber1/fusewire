// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/connection_end.h"

#include <fcntl.h>
#include <sys/poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdint>
#include <string>
#include <tuple>

#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/proc_file.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;

constexpr uint32_t kConnection = 7;

// ConnectionAbort::Open has no test here, as it needs root and a connection of
// the kernel. The planned guest test on Linux 6.18 and 7.3, of a mount that a
// signal ends, is to cover it.

// A directory that stands for fusectl, with one connection; and for the
// device one end of a socket pair, which polls POLLHUP once the other is
// closed, as /dev/fuse polls POLLERR once the connection has ended.
class ConnectionEndTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string root =
        ::testing::TempDir() + "/" +
        ::testing::UnitTest::GetInstance()->current_test_info()->name();
    ASSERT_THAT(bedrock::syscalls::mkdir(root, 0700), IsOk());
    ASSERT_THAT(
        bedrock::syscalls::mkdir(absl::StrCat(root, "/", kConnection), 0700),
        IsOk());
    abort_file_ = absl::StrCat(root, "/", kConnection, "/abort");
    ASSERT_THAT(bedrock::WriteStringToFile(abort_file_, ""), IsOk());
    ASSERT_OK_AND_ASSIGN(fusectl_,
                         bedrock::BackingOpenat(bedrock::DirFd::Cwd(), root,
                                                O_RDONLY | O_DIRECTORY));
    ASSERT_OK_AND_ASSIGN(stop_, bedrock::syscalls::eventfd(0));
    ASSERT_OK_AND_ASSIGN(
        std::tie(kernel_, device_),
        bedrock::syscalls::socketpair(AF_UNIX, SOCK_STREAM, 0));
  }

  std::string abort_file_;
  bedrock::FileDescriptor fusectl_;
  bedrock::FileDescriptor stop_;
  bedrock::FileDescriptor kernel_;
  bedrock::FileDescriptor device_;
};

TEST_F(ConnectionEndTest, AStopAbortsTheConnectionAndStaysPending) {
  ASSERT_OK_AND_ASSIGN(ConnectionAbort ender,
                       ConnectionAbort::OpenIn(fusectl_, kConnection));
  ASSERT_THAT(bedrock::syscalls::eventfd_write(stop_, 1), IsOk());
  EXPECT_THAT(WaitForEnd(device_, stop_, ender), IsOk());
  EXPECT_THAT(bedrock::ReadProcFile(abort_file_), IsOkAndHolds("1"));
  EXPECT_THAT(bedrock::syscalls::poll(stop_, POLLIN, 0), IsOkAndHolds(POLLIN));
}

TEST_F(ConnectionEndTest, AnEndedConnectionIsNotAborted) {
  ASSERT_OK_AND_ASSIGN(ConnectionAbort ender,
                       ConnectionAbort::OpenIn(fusectl_, kConnection));
  kernel_ = bedrock::FileDescriptor();
  EXPECT_THAT(WaitForEnd(device_, stop_, ender), IsOk());
  EXPECT_THAT(bedrock::ReadProcFile(abort_file_), IsOkAndHolds(""));
}

TEST_F(ConnectionEndTest, AConnectionThatIsNotThereIsRefused) {
  EXPECT_EQ(bedrock::StatusToErrno(
                ConnectionAbort::OpenIn(fusectl_, kConnection + 1).status()),
            ENOENT);
}

}  // namespace
}  // namespace fusewire

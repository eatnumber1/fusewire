// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The case of the loopback test that only the loopback_test target runs: it is
// about the kernel, not the server (see loopback_test.cc).

#include <fcntl.h>
#include <sys/mount.h>  // IWYU pragma: keep (MNT_FORCE)

#include <memory>
#include <string>
#include <string_view>

#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "examples/loopback/guest/testonly/loopback_fixtures.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "test/qemu/guest/daemon_mount.h"

namespace loopback {
namespace {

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

}  // namespace
}  // namespace loopback

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// No proof tried for the cases of this file: each is about what the kernel asks
// for, and its comment says why.

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/mman.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <string_view>

#include "absl/cleanup/cleanup.h"
#include "bedrock/ioctl_requests.h"  // IWYU pragma: keep
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "examples/loopback/guest/testonly/loopback_fixtures.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace loopback {
namespace {

// No proof is possible: it is about what the kernel asks for.
TEST_F(LoopbackSetidTest, AWriteByAUserTakesThemAwayByTheServer) {
  auto write = [](const FileDescriptor &file) {
    return syscalls::pwrite(file, "P", 1, 0).status();
  };
  EXPECT_THAT(ModeAfter(Alice(), write), IsOkAndHolds(kWithoutSetids));
  EXPECT_THAT(ModeAfter(Root(), write), IsOkAndHolds(kSetids));
}

// The source takes no write of a file that was made immutable since it was
// opened (fs/ext4/file.c:ext4_generic_write_checks, Linux v6.18 and v7.3), so
// what a mapping changed is lost. One close is told, and a reader's, which
// gives 0 in the source, must not be that one.
// No proof is possible: the kernel decides which close it tells.
TEST_F(LoopbackTest, AReadersCloseTakesNoWritersError) {
  constexpr std::string_view kBefore = "before";
  constexpr size_t kBytes = kBefore.size();
  ASSERT_THAT(WriteFile(Source("file"), kBefore), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor source,
                       syscalls::open(Source("file"), O_RDONLY));
  int flags = 0;
  ASSERT_THAT(syscalls::ioctl<FS_IOC_GETFLAGS>(source, &flags), IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor writer,
                       syscalls::open(Mount("file"), O_RDWR));
  ASSERT_OK_AND_ASSIGN(FileDescriptor reader,
                       syscalls::open(Mount("file"), O_RDONLY));
  ASSERT_OK_AND_ASSIGN(void *mapped,
                       syscalls::mmap(nullptr, kBytes, PROT_READ | PROT_WRITE,
                                      MAP_SHARED, writer, 0));
  absl::Cleanup unmap = [mapped] {
    EXPECT_THAT(syscalls::munmap(mapped, kBytes), IsOk());
  };
  int immutable = flags | FS_IMMUTABLE_FL;
  ASSERT_THAT(syscalls::ioctl<FS_IOC_SETFLAGS>(source, &immutable), IsOk());
  absl::Cleanup restore = [&source, &flags] {
    EXPECT_THAT(syscalls::ioctl<FS_IOC_SETFLAGS>(source, &flags), IsOk());
  };
  std::ranges::copy(std::string_view("mapped"), static_cast<char *>(mapped));
  EXPECT_THAT(reader.Close(), IsOk());
  EXPECT_EQ(bedrock::StatusToErrno(writer.Close()), EIO);
}

}  // namespace
}  // namespace loopback

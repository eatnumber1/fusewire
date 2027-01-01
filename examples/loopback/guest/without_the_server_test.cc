// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The cases of the loopback test that only the loopback_test target runs: they
// do not differ with the server (see loopback_test.cc).

#include <fcntl.h>
#include <sys/mount.h>  // IWYU pragma: keep (MNT_FORCE)
#include <sys/stat.h>
#include <sys/types.h>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/strings/str_cat.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "examples/loopback/closer.h"
#include "examples/loopback/guest/testonly/loopback_fixtures.h"
#include "examples/loopback/source_calls.h"
#include "examples/loopback/source_nodes.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "test/qemu/guest/daemon_mount.h"
#include "test/qemu/guest/guest.h"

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

// A create that finds a file there and empties it takes setuid and setgid from
// it where the kernel says so. Not through the mount: the kernel asks for a
// name right before it creates it, as it keeps no name here, and nothing that a
// test can wait for is in between.
// No proof: it is the source's kernel that takes the bits. None tried.
TEST_F(LoopbackSetidTest, ACreateThatEmptiesAFileTakesThemAwayIfAsked) {
  ASSERT_OK_AND_ASSIGN(absl_nonnull std::unique_ptr<Closer> closer,
                       Closer::Create());
  ASSERT_OK_AND_ASSIGN(
      FileDescriptor root,
      syscalls::open(Source(""), O_PATH | O_DIRECTORY | O_CLOEXEC));
  ASSERT_OK_AND_ASSIGN(absl_nonnull std::unique_ptr<SourceNodes> nodes,
                       SourceNodes::Of(std::move(root), std::nullopt, *closer));
  ASSERT_THAT(WriteFile(Source("file"), "program"), IsOk());
  // Asked first: the thread has CAP_FSETID again for the create after it.
  for (uid_t who : {dcfs::kAliceUid, uid_t{0}}) {
    for (bool kill : {true, false}) {
      SCOPED_TRACE(absl::StrCat("uid ", who, kill ? ", asked" : ", not asked"));
      ASSERT_THAT(syscalls::chmod(Source("file"), kSetids), IsOk());
      ASSERT_THAT(CreateFile(*nodes, {.uid = who, .gid = who}, nodes->root(),
                             {.name = "file",
                              .flags = O_WRONLY | O_CREAT | O_TRUNC,
                              .mode = kWithoutSetids,
                              .kill_suidgid = kill}),
                  IsOk());
      ASSERT_OK_AND_ASSIGN(struct stat st, syscalls::stat(Source("file")));
      EXPECT_EQ(st.st_mode & ALLPERMS, kill ? kWithoutSetids : kSetids);
      EXPECT_EQ(st.st_size, 0);
    }
  }
}

}  // namespace
}  // namespace loopback

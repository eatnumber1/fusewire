// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/loopback/source_calls.h"

#include <fcntl.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/cleanup/cleanup.h"
#include "absl/status/status_matchers.h"
#include "bedrock/fd.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "examples/loopback/closer.h"
#include "examples/loopback/source_nodes.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace loopback {
namespace {

using ::absl_testing::IsOk;

// No proof: what syncfs(2) takes is the kernel's to say. No guest test either
// until bedrock has a guest of Linux 7.4, the first that sends SYNCFS to a
// server of /dev/fuse.
TEST(SourceCallsTest, SyncfsTakesWhatTheRootIsOpenedAs) {
  ASSERT_OK_AND_ASSIGN(std::string source, bedrock::MakeTempDirectory(
                                               testing::TempDir(), "source"));
  absl::Cleanup remove = [&] { bedrock::RemoveAll(source); };
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor root,
      bedrock::syscalls::open(source, O_PATH | O_DIRECTORY | O_CLOEXEC));
  ASSERT_OK_AND_ASSIGN(absl_nonnull std::unique_ptr<Closer> closer,
                       Closer::Create());
  ASSERT_OK_AND_ASSIGN(absl_nonnull std::unique_ptr<SourceNodes> nodes,
                       SourceNodes::Of(std::move(root), std::nullopt, *closer));

  EXPECT_THAT(SyncFileSystem(*nodes->root()), IsOk());
}

}  // namespace
}  // namespace loopback

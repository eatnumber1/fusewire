// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/loopback/source_calls.h"

#include <fcntl.h>

#include <cerrno>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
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
using ::testing::AnyOf;
using ::testing::Eq;

class SourceCallsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(
        source_, bedrock::MakeTempDirectory(testing::TempDir(), "source"));
    ASSERT_OK_AND_ASSIGN(closer_, Closer::Create());
    ASSERT_OK_AND_ASSIGN(nodes_, NodesOf(source_));
  }
  void TearDown() override { bedrock::RemoveAll(source_); }

  absl::StatusOr<absl_nonnull std::unique_ptr<SourceNodes>> NodesOf(
      const std::string &directory) {
    ASSIGN_OR_RETURN(
        bedrock::FileDescriptor root,
        bedrock::syscalls::open(directory, O_PATH | O_DIRECTORY | O_CLOEXEC));
    return SourceNodes::Of(std::move(root), std::nullopt, *closer_);
  }

  std::string source_;
  std::unique_ptr<Closer> absl_nullable closer_;
  std::unique_ptr<SourceNodes> absl_nullable nodes_;
};

// No proof: what syncfs(2) takes is the kernel's to say. No guest test either
// until bedrock has a guest of Linux 7.4, the first that sends SYNCFS to a
// server of /dev/fuse.
TEST_F(SourceCallsTest, SyncfsTakesWhatTheRootIsOpenedAs) {
  EXPECT_THAT(SyncFileSystem(nodes_->root()), IsOk());
}

// No proof tried: it is about what the kernel remembers.
TEST_F(SourceCallsTest, ANameInMemoryLeadsToItsNodeWithoutAWait) {
  ASSERT_THAT(bedrock::syscalls::open(source_ + "/file", O_RDWR | O_CREAT,
                                      S_IRUSR | S_IWUSR),
              IsOk());
  ASSERT_OK_AND_ASSIGN(Entry found,
                       LookUpNameInMemory(*nodes_, nodes_->root(), "file"));
  ASSERT_OK_AND_ASSIGN(Entry waited,
                       LookUpName(*nodes_, nodes_->root(), "file"));
  EXPECT_THAT(found.node, Eq(waited.node));
}

// No proof tried: it is about what the kernel remembers.
TEST_F(SourceCallsTest, ANameThatNobodyAskedForIsLeftToAWait) {
  EXPECT_THAT(bedrock::StatusToErrno(
                  LookUpNameInMemory(*nodes_, nodes_->root(), "new").status()),
              Eq(EAGAIN));
}

// No proof tried: only the kernel knows what is mounted. That file system may
// have to ask a server.
TEST_F(SourceCallsTest, ANameOnAnotherMountIsLeftToAWait) {
  ASSERT_OK_AND_ASSIGN(absl_nonnull std::unique_ptr<SourceNodes> nodes,
                       NodesOf("/"));
  ASSERT_THAT(LookUpName(*nodes, nodes->root(), "proc"), IsOk());
  // EAGAIN: the kernel does not know the name yet.
  EXPECT_THAT(bedrock::StatusToErrno(
                  LookUpNameInMemory(*nodes, nodes->root(), "proc").status()),
              AnyOf(Eq(EXDEV), Eq(EAGAIN)));
}

}  // namespace
}  // namespace loopback

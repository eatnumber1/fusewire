// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/kernel_holds.h"

#include <linux/fuse.h>
#include <sys/stat.h>

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "fusewire/fuse_wire.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace fusewire {
namespace {

using ::testing::IsNull;
using ::testing::Ne;

// chosen: any number but the root's.
constexpr uint64_t kId = 5;

class KernelHoldsTest : public testing::Test {
 protected:
  void Forget(uint64_t id, uint64_t lookups) {
    std::vector<dcfs::ForgetOne> forgets = {{.nodeid = id, .nlookup = lookups}};
    holds_.Forget(forgets);
  }

  absl_nonnull std::shared_ptr<Node> root_ = std::make_shared<Node>();
  KernelHolds holds_{root_};
};

TEST_F(KernelHoldsTest, ANodeStaysUntilItsLastLookupIsForgotten) {
  auto node = std::make_shared<Node>();
  std::weak_ptr<Node> watched = node;
  holds_.AddLookup(kId, S_IFREG, node);
  holds_.AddLookup(kId, S_IFREG, node);
  holds_.AddLookup(kId, S_IFREG, std::move(node));

  Forget(kId, 2);
  EXPECT_EQ(holds_.FindNode(kId), watched.lock());
  EXPECT_FALSE(watched.expired());

  Forget(kId, 1);
  EXPECT_THAT(holds_.FindNode(kId), IsNull());
  EXPECT_TRUE(watched.expired());
}

TEST_F(KernelHoldsTest, AForgottenNodeStaysForWhoeverUsesIt) {
  holds_.AddLookup(kId, S_IFREG, std::make_shared<Node>());
  std::shared_ptr<Node> used = holds_.FindNode(kId);
  std::weak_ptr<Node> watched = used;

  Forget(kId, 1);
  EXPECT_FALSE(watched.expired());

  used.reset();
  EXPECT_TRUE(watched.expired());
}

TEST_F(KernelHoldsTest, OneMessageForgetsSeveralNodes) {
  holds_.AddLookup(kId, S_IFREG, std::make_shared<Node>());
  holds_.AddLookup(kId + 1, S_IFREG, std::make_shared<Node>());
  std::vector<dcfs::ForgetOne> forgets = {{.nodeid = kId, .nlookup = 1},
                                          {.nodeid = kId + 1, .nlookup = 1}};
  holds_.Forget(forgets);
  EXPECT_THAT(holds_.FindNode(kId), IsNull());
  EXPECT_THAT(holds_.FindNode(kId + 1), IsNull());
}

TEST_F(KernelHoldsTest, ANewNodeTakesTheNumberOfAnotherAndItsLookups) {
  auto first = std::make_shared<Node>();
  std::weak_ptr<Node> watched = first;
  auto second = std::make_shared<Node>();
  holds_.AddLookup(kId, S_IFREG, std::move(first));
  holds_.AddLookup(kId, S_IFREG, second);
  EXPECT_TRUE(watched.expired());

  Forget(kId, 1);
  EXPECT_EQ(holds_.FindNode(kId), second);
  Forget(kId, 1);
  EXPECT_THAT(holds_.FindNode(kId), IsNull());
}

TEST_F(KernelHoldsTest, ANodeHasTheTypeThatItWasLastGivenWith) {
  EXPECT_EQ(holds_.TypeOf(FUSE_ROOT_ID), S_IFDIR);
  EXPECT_EQ(holds_.TypeOf(kId), 0);
  holds_.AddLookup(kId, S_IFREG, std::make_shared<Node>());
  EXPECT_EQ(holds_.TypeOf(kId), S_IFREG);
  holds_.AddLookup(kId, S_IFLNK, std::make_shared<Node>());
  EXPECT_EQ(holds_.TypeOf(kId), S_IFLNK);
}

TEST_F(KernelHoldsTest, TheRootIsNeverForgotten) {
  holds_.AddLookup(FUSE_ROOT_ID, S_IFREG, root_);
  Forget(FUSE_ROOT_ID, 2);
  EXPECT_EQ(holds_.FindNode(FUSE_ROOT_ID), root_);
}

TEST_F(KernelHoldsTest, AForgetOfANodeThatIsNotHeldDoesNothing) {
  Forget(kId, 1);
  EXPECT_THAT(holds_.FindNode(kId), IsNull());
}

TEST_F(KernelHoldsTest, AnOpenFileStaysUntilItIsTaken) {
  auto file = std::make_unique<OpenFile>();
  OpenFile *opened = file.get();
  uint64_t handle = holds_.AddOpenFile(std::move(file));
  EXPECT_EQ(holds_.FindOpenFile(handle), opened);

  std::unique_ptr<OpenFile> taken = holds_.TakeOpenFile(handle);
  EXPECT_EQ(taken.get(), opened);
  EXPECT_THAT(holds_.FindOpenFile(handle), IsNull());
  EXPECT_THAT(holds_.TakeOpenFile(handle), IsNull());
}

TEST_F(KernelHoldsTest, NoTwoOpenFilesHaveOneNumber) {
  uint64_t first = holds_.AddOpenFile(std::make_unique<OpenFile>());
  holds_.TakeOpenFile(first);
  EXPECT_THAT(holds_.AddOpenFile(std::make_unique<OpenFile>()), Ne(first));
}

}  // namespace
}  // namespace fusewire

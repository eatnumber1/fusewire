// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/loopback/closer.h"

#include <sys/poll.h>
#include <sys/socket.h>

#include <memory>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/status_matchers.h"
#include "bedrock/fd.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace loopback {
namespace {

using ::absl_testing::IsOkAndHolds;

// The other end of a socket says when one is closed.
// No proof tried: crux-llvm runs no threads.
TEST(CloserTest, ClosesEachDescriptorWithoutAnotherAndTheRestBeforeItsEnd) {
  // chosen: a few, since the second already needs a new call of the pool.
  constexpr int kRounds = 5;
  ASSERT_OK_AND_ASSIGN(absl_nonnull std::unique_ptr<Closer> closer,
                       Closer::Create());
  for (int i = 0; i < kRounds; ++i) {
    ASSERT_OK_AND_ASSIGN(
        auto sockets, bedrock::syscalls::socketpair(AF_UNIX, SOCK_STREAM, 0));
    auto &[other, closed] = sockets;
    closer->Close(std::move(closed));
    EXPECT_THAT(bedrock::syscalls::poll(other, /*events=*/0, /*timeout_ms=*/-1),
                IsOkAndHolds(POLLHUP));
  }
  std::vector<bedrock::FileDescriptor> others;
  others.reserve(kRounds);
  for (int i = 0; i < kRounds; ++i) {
    ASSERT_OK_AND_ASSIGN(
        auto sockets, bedrock::syscalls::socketpair(AF_UNIX, SOCK_STREAM, 0));
    auto &[other, closed] = sockets;
    closer->Close(std::move(closed));
    others.push_back(std::move(other));
  }
  closer.reset();
  for (const bedrock::FileDescriptor &other : others) {
    EXPECT_THAT(bedrock::syscalls::poll(other, /*events=*/0, /*timeout_ms=*/0),
                IsOkAndHolds(POLLHUP));
  }
}

}  // namespace
}  // namespace loopback

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The commands of a pool, against a stand-in for the kernel's side of the ring.
#include "fusewire/payload_pool.h"

#include <linux/fuse.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/testonly/fake_queue.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::Eq;
using ::testing::Optional;
using ::testing::SizeIs;

// chosen: distinct values, so that one read from the wrong place shows.
constexpr uint16_t kQueue = 3;
constexpr size_t kPayloadSize = size_t{1} << 20;
// All of them that 32 bits can count the bytes of.
constexpr size_t kBuffers = 4095;

class PayloadPoolTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Any file: nothing reads it.
    ASSERT_OK_AND_ASSIGN(device_, bedrock::syscalls::mkstemp(path_));
  }

  std::string path_ = ::testing::TempDir() + "/device.XXXXXX";
  bedrock::FileDescriptor device_;
  FakeQueue queue_;
};

// No proof tried, here and below: these are coroutines over ringwork and
// liburing, and the proofs have no stand-ins for those.
TEST_F(PayloadPoolTest, MakeQueueAsksForZeroCopyAndSaysThatItCannot) {
  co::Request<absl::Status> made(queue_,
                                 PayloadPool::MakeQueue(device_, kQueue));
  made.Start();
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_ADD_QUEUE));
  EXPECT_THAT(queue_.command().qid, Eq(kQueue));
  EXPECT_THAT(queue_.command().flags, Eq(FUSE_URING_ZERO_COPY));
  queue_.Fail(EPERM);
  EXPECT_THAT(made.result(),
              Optional(::testing::ResultOf(&bedrock::GetErrnoFromStatus,
                                           IsOkAndHolds(EPERM))));
}

// No proof tried: see above.
TEST_F(PayloadPoolTest, GiveToGivesTheKernelEachBuffer) {
  ASSERT_OK_AND_ASSIGN(PayloadPool pool,
                       PayloadPool::ForPayloadsOf(kPayloadSize));
  EXPECT_THAT(pool.buffers(), Eq(kBuffers));
  co::Request<absl::Status> given(queue_, pool.GiveTo(device_, kQueue));
  given.Start();
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_ADD_BUFPOOL));
  EXPECT_THAT(queue_.command().qid, Eq(kQueue));
  EXPECT_THAT(queue_.command().flags, Eq(0));
  queue_.Succeed();
  EXPECT_THAT(given.result(), Optional(IsOk()));
  // The last one is there too, and it is the memory that the kernel has.
  constexpr size_t kLast = (kBuffers - 1) * kPayloadSize;
  std::span<char> last = pool.At(kLast);
  EXPECT_THAT(last, SizeIs(kPayloadSize));
  last.back() = 'x';
  EXPECT_THAT(queue_.pool(), SizeIs(kBuffers * kPayloadSize));
  EXPECT_THAT(queue_.pool().back(), Eq('x'));
}

}  // namespace
}  // namespace fusewire

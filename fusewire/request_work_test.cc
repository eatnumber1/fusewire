// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How much a thread computes before its other requests get a turn, where
// bounded_work_test takes that on trust (work.txt). No proof tried: that is the
// proof, which can't see how many forgets a message has.
#include <linux/fuse.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/work_count.h"
#include "fusewire/device_messages.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/kernel_holds.h"
#include "fusewire/node_ref.h"
#include "fusewire/ring_slot.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/testonly/fake_io.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::Le;

constexpr uint64_t kFirstNode = 2;
// chosen: any number but 0, which TypeOf has for no node.
constexpr uint32_t kType = 1;
// The most that the kernel has given in one message was 5,511.
constexpr uint32_t kForgets = 6000;
// chosen: 64 forgets take about 4,000 blocks, and the whole message 137,000.
constexpr uint64_t kMostBlocks = 5000;

using Holds = KernelHolds<int, int>;

// Keeps nodes for the kernel, and nothing else.
class Keeper final : public RequestServer {
 public:
  int root = 0;
  Holds holds{root};

  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest & /*slot*/) override {
    co_return absl::UnimplementedError("there is no ring here");
  }
  co::Co<absl::Status> Forget(
      std::span<const dcfs::ForgetOne> forgets) override {
    static_cast<void>(holds.Forget(forgets));
    co_return absl::OkStatus();
  }
};

template <typename T>
std::string Raw(const T &value) {
  auto bytes = std::bit_cast<std::array<char, sizeof(T)>>(value);
  return {bytes.begin(), bytes.end()};
}

TEST(RequestWorkTest, AMessageOfManyForgets) {
  ASSERT_OK_AND_ASSIGN(
      auto sockets, bedrock::syscalls::socketpair(AF_UNIX, SOCK_SEQPACKET, 0));
  auto &[kernel, device] = sockets;
  Keeper keeper;
  std::string message =
      Raw(fuse_batch_forget_in{.count = kForgets, .dummy = 0});
  for (uint64_t i = 0; i < kForgets; ++i) {
    keeper.holds.AddLookup(kFirstNode + i, kType, MakeNode<int>(0));
    message += Raw(fuse_forget_one{.nodeid = kFirstNode + i, .nlookup = 1});
  }
  fuse_in_header header = {};
  header.len = static_cast<uint32_t>(sizeof(header) + message.size());
  header.opcode = FUSE_BATCH_FORGET;
  message.insert(0, Raw(header));
  DeviceMessages messages(
      device, message.size(), keeper, [](uint64_t) {},
      [](const absl::Status &) {});
  ASSERT_THAT(messages.Open(1), IsOk());
  ASSERT_THAT(bedrock::BackingWrite(kernel, message.data(), message.size()),
              IsOkAndHolds(message.size()));

  co::FakeIo io;
  co::Request<absl::Status> request(io, messages.Serve(0));
  uint64_t before = bedrock::BlocksRun();
  request.Start();
  uint64_t first = bedrock::BlocksRun() - before;
  uint64_t most = 0;
  while (keeper.holds.TypeOf(kFirstNode + kForgets - 1) != 0) {
    before = bedrock::BlocksRun();
    io.Finish(0);
    most = std::max(most, bedrock::BlocksRun() - before);
  }
  // The first step reads the message too.
  EXPECT_THAT(first, Le(kMostBlocks));
  EXPECT_THAT(most, Le(kMostBlocks));
}

}  // namespace
}  // namespace fusewire

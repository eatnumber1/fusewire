// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The messages of /dev/fuse, from a socket that keeps them apart as it does.
#include "fusewire/device_messages.h"

#include <fcntl.h>
#include <linux/fuse.h>
#include <sys/socket.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/ring_slot.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/testonly/fake_io.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Gt;
using ::testing::Lt;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::ResultOf;

// chosen: distinct values, so that one in the wrong place shows.
constexpr size_t kPayloadSize = 8192;
constexpr uint64_t kNode = 5;
constexpr uint64_t kLookups = 6;
constexpr uint64_t kUnique = 42;

// Writes down the forgets.
class ForgetRecorder final : public RequestServer {
 public:
  // Each node with its number of lookups.
  std::vector<std::pair<uint64_t, uint64_t>> forgets;

  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &) override {
    co_return bedrock::ErrnoToStatus(ENOSYS, "there is no ring here");
  }
  void Forget(std::span<const dcfs::ForgetOne> forgotten) override {
    for (const dcfs::ForgetOne &each : forgotten) {
      forgets.emplace_back(each.nodeid, each.nlookup);
    }
  }
};

template <typename T>
std::string Raw(const T &value) {
  auto bytes = std::bit_cast<std::array<char, sizeof(T)>>(value);
  return {bytes.begin(), bytes.end()};
}

class DeviceMessagesTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(
        std::tie(kernel_, device_),
        bedrock::syscalls::socketpair(AF_UNIX, SOCK_SEQPACKET, 0));
    // A reply that is missing fails a test, and does not hang it.
    ASSERT_THAT(bedrock::syscalls::fcntl<F_SETFL>(kernel_, O_NONBLOCK), IsOk());
    ASSERT_THAT(messages_.Open(), IsOk());
  }

  // Has the kernel's side send a message.
  void Send(uint32_t opcode, std::string_view body) {
    fuse_in_header header = {};
    header.len = static_cast<uint32_t>(sizeof(header) + body.size());
    header.opcode = opcode;
    header.unique = kUnique;
    header.nodeid = kNode;
    std::string message = Raw(header) + std::string(body);
    ASSERT_THAT(bedrock::BackingWrite(kernel_, message.data(), message.size()),
                IsOkAndHolds(message.size()));
  }

  std::vector<uint64_t> interrupted_;
  bedrock::FileDescriptor kernel_;
  bedrock::FileDescriptor device_;
  ForgetRecorder server_;
  DeviceMessages messages_{
      device_, kPayloadSize, server_,
      [this](uint64_t unique) { interrupted_.push_back(unique); }};
  co::FakeIo io_;
};

TEST_F(DeviceMessagesTest, ReadsAllThatIsThereAndThenWaits) {
  fuse_forget_in one = {.nlookup = kLookups};
  Send(FUSE_FORGET, Raw(one));
  fuse_batch_forget_in two = {.count = 2, .dummy = 0};
  Send(FUSE_BATCH_FORGET,
       Raw(two) + Raw(fuse_forget_one{.nodeid = kNode + 1, .nlookup = 1}) +
           Raw(fuse_forget_one{.nodeid = kNode + 2, .nlookup = 2}));
  co::Request<absl::Status> request(io_, messages_.Serve());
  request.Start();
  EXPECT_THAT(server_.forgets,
              ElementsAre(Pair(kNode, kLookups), Pair(kNode + 1, 1),
                          Pair(kNode + 2, 2)));
  ASSERT_THAT(io_.in_flight(), Eq(1));

  // An interrupt leaves it waiting, like a forget.
  Send(FUSE_INTERRUPT, Raw(fuse_interrupt_in{.unique = kUnique + 1}));
  io_.Finish(0);
  EXPECT_THAT(interrupted_, ElementsAre(kUnique + 1));
  ASSERT_THAT(io_.in_flight(), Eq(1));
  Send(FUSE_FORGET, Raw(one));
  io_.Finish(0);
  EXPECT_THAT(server_.forgets.size(), Eq(4));
  EXPECT_THAT(request.result(), Eq(std::nullopt));

  kernel_ = bedrock::FileDescriptor();
  io_.Finish(0);
  EXPECT_THAT(request.result(),
              Optional(ResultOf(&bedrock::StatusToErrno, Eq(EIO))));
}

// No proof tried: the proofs have no stand-ins for what this class is made of,
// ringwork and Abseil's mutex. That OfSize gives the errno is proved
// (bedrock/syscalls_proof/unforked_memory_proof_test.cc).
TEST_F(DeviceMessagesTest, WithoutMemoryItDoesNotOpen) {
  DeviceMessages messages(device_, std::numeric_limits<size_t>::max() / 2,
                          server_, [](uint64_t) {});
  EXPECT_THAT(bedrock::GetErrnoFromStatus(messages.Open()),
              IsOkAndHolds(ENOMEM));
}

// No proof tried, as above.
TEST_F(DeviceMessagesTest, WithoutADeviceItDoesNotOpen) {
  bedrock::FileDescriptor none;
  DeviceMessages messages(none, kPayloadSize, server_, [](uint64_t) {});
  EXPECT_THAT(bedrock::GetErrnoFromStatus(messages.Open()),
              IsOkAndHolds(EBADF));
}

TEST_F(DeviceMessagesTest, ACallerServesAllThatIsThere) {
  EXPECT_THAT(messages_.ServeThoseThere(), IsOk());
  // chosen: more than the coroutine reads in one go.
  constexpr size_t kMany = 100;
  for (size_t i = 0; i < kMany; ++i) {
    Send(FUSE_FORGET, Raw(fuse_forget_in{.nlookup = kLookups}));
  }
  Send(FUSE_INTERRUPT, Raw(fuse_interrupt_in{.unique = kUnique + 1}));
  EXPECT_THAT(messages_.ServeThoseThere(), IsOk());
  EXPECT_THAT(server_.forgets.size(), Eq(kMany));
  EXPECT_THAT(interrupted_, ElementsAre(kUnique + 1));
  kernel_ = bedrock::FileDescriptor();
  EXPECT_THAT(bedrock::GetErrnoFromStatus(messages_.ServeThoseThere()),
              IsOkAndHolds(EIO));
}

TEST_F(DeviceMessagesTest, ManyMessagesLetOthersRunBetweenThem) {
  // chosen: several times what it reads in one go.
  constexpr size_t kMany = 100;
  for (size_t i = 0; i < kMany; ++i) {
    Send(FUSE_FORGET, Raw(fuse_forget_in{.nlookup = kLookups}));
  }
  co::Request<absl::Status> request(io_, messages_.Serve());
  request.Start();
  // It waits, though the device has more.
  EXPECT_THAT(server_.forgets.size(), AllOf(Gt(0), Lt(kMany)));
  for (size_t before = 0; server_.forgets.size() < kMany;) {
    ASSERT_THAT(server_.forgets.size(), Gt(before));
    before = server_.forgets.size();
    ASSERT_THAT(io_.in_flight(), Eq(1));
    io_.Finish(0);
  }
  kernel_ = bedrock::FileDescriptor();
  io_.Finish(0);
}

TEST_F(DeviceMessagesTest, ARequestThatBelongsOnARingIsAnsweredEio) {
  Send(FUSE_GETATTR, Raw(fuse_getattr_in{}));
  // One that the decoder refuses, too.
  Send(FUSE_OPEN, "");
  co::Request<absl::Status> request(io_, messages_.Serve());
  request.Start();
  for (int i = 0; i < 2; ++i) {
    std::array<char, sizeof(fuse_out_header)> reply = {};
    ASSERT_THAT(bedrock::BackingRead(kernel_, reply.data(), reply.size()),
                IsOkAndHolds(reply.size()));
    EXPECT_THAT(bedrock::Load<fuse_out_header>(reply).unique, Eq(kUnique));
    EXPECT_THAT(bedrock::Load<fuse_out_header>(reply).error, Eq(-EIO));
  }
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  kernel_ = bedrock::FileDescriptor();
  io_.Finish(0);
}

TEST_F(DeviceMessagesTest, AWaitThatFailsEndsIt) {
  co::Request<absl::Status> request(io_, messages_.Serve());
  request.Start();
  io_.FinishWith(0, -ENOMEM);
  EXPECT_THAT(request.result(),
              Optional(ResultOf(&bedrock::StatusToErrno, Eq(ENOMEM))));
}

}  // namespace
}  // namespace fusewire

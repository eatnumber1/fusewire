// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The commands of a slot, against a stand-in for the kernel's side of the ring.
#include "fusewire/ring_slot.h"

#include <liburing/io_uring.h>
#include <linux/fuse.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/fuse_device.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/testonly/fake_queue.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/inbox.h"
#include "ringwork/testonly/fake_io.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::Optional;
using ::testing::SizeIs;

// chosen: distinct values, so that one read from the wrong place shows.
constexpr uint16_t kQueue = 3;
constexpr size_t kPayloadSize = 8192;
constexpr uint64_t kUnique = 42;
constexpr uint64_t kCommitId = FakeQueue::kCommitId;

// What the result of a coroutine is that has ended with the errno `error`.
auto EndedWith(int error) {
  return Optional(
      ::testing::ResultOf(&bedrock::GetErrnoFromStatus, IsOkAndHolds(error)));
}

class RingSlotTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Any file: nothing reads it.
    absl::StatusOr<bedrock::FileDescriptor> device =
        bedrock::syscalls::mkstemp(path_);
    ASSERT_THAT(device, IsOk());
    device_ = *std::move(device);
  }

  // Whether the entry's descriptor is the device.
  bool IsOfTheDevice(const io_uring_sqe &entry) const {
    absl::StatusOr<struct stat> named =
        bedrock::syscalls::stat(absl::StrCat("/proc/self/fd/", entry.fd));
    absl::StatusOr<struct stat> device = bedrock::syscalls::stat(path_);
    return named.ok() && device.ok() && named->st_dev == device->st_dev &&
           named->st_ino == device->st_ino;
  }

  std::string path_ = ::testing::TempDir() + "/device.XXXXXX";
  bedrock::FileDescriptor device_;
  FakeQueue queue_;
  RingSlot slot_{device_, kQueue, kPayloadSize};
};

TEST_F(RingSlotTest, RegisterGivesTheKernelItsBuffers) {
  co::Request<absl::Status> request(queue_, slot_.Register());
  request.Start();
  EXPECT_THAT(queue_.entry().opcode, Eq(IORING_OP_URING_CMD));
  EXPECT_TRUE(IsOfTheDevice(queue_.entry()));
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_REGISTER));
  EXPECT_THAT(queue_.command().qid, Eq(kQueue));
  EXPECT_THAT(queue_.command().flags, Eq(0u));
  EXPECT_THAT(queue_.payload_buffer(), SizeIs(kPayloadSize));
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  queue_.Fail(EAGAIN);
  EXPECT_THAT(request.result(), EndedWith(EAGAIN));
}

TEST_F(RingSlotTest, ARequestIsReadAndItsReplySent) {
  co::Request<absl::Status> first(queue_, slot_.Register());
  first.Start();
  queue_.Send(FUSE_WRITE, kUnique, "op", "written");
  ASSERT_THAT(first.result(), Optional(IsOk()));
  EXPECT_THAT(slot_.header().opcode, Eq(FUSE_WRITE));
  EXPECT_THAT(slot_.header().unique, Eq(kUnique));
  EXPECT_THAT(std::string_view(slot_.op_header().data(), 2), Eq("op"));
  EXPECT_THAT(std::string_view(slot_.payload().data(), slot_.payload().size()),
              Eq("written"));

  constexpr std::string_view kReply = "the reply";
  std::ranges::copy(kReply, slot_.reply_payload().begin());
  co::Request<absl::Status> second(queue_, slot_.Reply(kReply.size()));
  second.Start();
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_COMMIT_AND_FETCH));
  EXPECT_TRUE(IsOfTheDevice(queue_.entry()));
  EXPECT_THAT(queue_.command().qid, Eq(kQueue));
  EXPECT_THAT(queue_.command().commit_id, Eq(kCommitId));
  EXPECT_THAT(queue_.reply_header().unique, Eq(kUnique));
  EXPECT_THAT(queue_.reply_header().error, Eq(0));
  EXPECT_THAT(queue_.reply_header().len,
              Eq(sizeof(fuse_out_header) + kReply.size()));
  EXPECT_THAT(queue_.reply(), Eq(kReply));

  queue_.Send(FUSE_LOOKUP, kUnique + 1, "", "name");
  ASSERT_THAT(second.result(), Optional(IsOk()));
  EXPECT_THAT(slot_.header().opcode, Eq(FUSE_LOOKUP));
  EXPECT_THAT(slot_.payload(), SizeIs(4));
}

TEST_F(RingSlotTest, AnErrnoGoesOutNegativeAndWithoutAPayload) {
  co::Request<absl::Status> first(queue_, slot_.Register());
  first.Start();
  queue_.Send(FUSE_LOOKUP, kUnique, "", "name");
  ASSERT_THAT(first.result(), Optional(IsOk()));
  co::Request<absl::Status> second(queue_, slot_.ReplyErrno(ENOENT));
  second.Start();
  EXPECT_THAT(queue_.reply_header().error, Eq(-ENOENT));
  EXPECT_THAT(queue_.reply_header().len, Eq(sizeof(fuse_out_header)));
  EXPECT_THAT(queue_.reply_header().unique, Eq(kUnique));
  EXPECT_THAT(queue_.reply(), SizeIs(0));
  queue_.Fail(ENOTCONN);
  EXPECT_THAT(second.result(), EndedWith(ENOTCONN));
}

// Answers a READLINK, and nothing else.
class ReadlinkServer final : public RequestServer {
 public:
  static constexpr std::string_view kTarget = "target";

  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &slot) override {
    if (slot.header().opcode != FUSE_READLINK) {
      co_return bedrock::ErrnoToStatus(ENOENT, "served");
    }
    std::ranges::copy(kTarget, slot.reply_payload().begin());
    co_return kTarget.size();
  }
  void Forget(std::span<const dcfs::ForgetOne>) override {}
};

TEST_F(RingSlotTest, ServeRepliesToEachRequestUntilTheConnectionEnds) {
  ReadlinkServer server;
  co::Request<absl::Status> serving(queue_, slot_.Serve(server));
  serving.Start();
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_REGISTER));

  queue_.Send(FUSE_READLINK, kUnique, "", "");
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_COMMIT_AND_FETCH));
  EXPECT_THAT(queue_.reply_header().unique, Eq(kUnique));
  EXPECT_THAT(queue_.reply_header().error, Eq(0));
  EXPECT_THAT(queue_.reply(), Eq(ReadlinkServer::kTarget));

  queue_.Send(FUSE_LOOKUP, kUnique + 1, "", "name");
  EXPECT_THAT(queue_.reply_header().unique, Eq(kUnique + 1));
  EXPECT_THAT(queue_.reply_header().error, Eq(-ENOENT));
  EXPECT_THAT(serving.result(), Eq(std::nullopt));

  queue_.Fail(ENOTCONN);
  EXPECT_THAT(serving.result(), EndedWith(ENOTCONN));
}

// Waits for an event before each reply.
class WaitingServer final : public RequestServer {
 public:
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &) override {
    absl::Status waited = co_await go_on_.Wait();
    if (!waited.ok()) co_return waited;
    co_return size_t{0};
  }
  void Forget(std::span<const dcfs::ForgetOne>) override {}

  void GoOn() { go_on_.Set(); }

 private:
  co::Event go_on_;
};

TEST_F(RingSlotTest, AnInterruptEndsItsRequestAloneWithEintr) {
  WaitingServer server;
  co::Request<absl::Status> serving(queue_, slot_.Serve(server));
  serving.Start();
  queue_.Send(FUSE_LOOKUP, kUnique, "", "name");
  slot_.Interrupt(kUnique + 1);
  queue_.inbox().FinishAnswered();
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_REGISTER));

  slot_.Interrupt(kUnique);
  queue_.inbox().FinishAnswered();
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_COMMIT_AND_FETCH));
  EXPECT_THAT(queue_.reply_header().unique, Eq(kUnique));
  EXPECT_THAT(queue_.reply_header().error, Eq(-EINTR));

  // It comes too late, and the next request is not cancelled.
  slot_.Interrupt(kUnique);
  queue_.Send(FUSE_LOOKUP, kUnique + 1, "", "name");
  server.GoOn();
  queue_.inbox().FinishAnswered();
  EXPECT_THAT(queue_.reply_header().unique, Eq(kUnique + 1));
  EXPECT_THAT(queue_.reply_header().error, Eq(0));
  queue_.Fail(ENOTCONN);
}

// The numbers must stay apart from the kernel's own, which are even and count
// up from 0, also when it sends them again with FUSE_UNIQUE_RESEND set.
TEST_F(RingSlotTest, ANumberOfOursIsNoneOfTheKernels) {
  ASSERT_OK_AND_ASSIGN(
      auto ends, bedrock::syscalls::socketpair(AF_UNIX, SOCK_SEQPACKET, 0));
  auto &[kernel, device] = ends;
  ASSERT_THAT(TakeWaitingRequest(device, /*node=*/1, /*count=*/3), IsOk());
  struct Sent {
    fuse_out_header header;
    fuse_notify_retrieve_out retrieve;
  };
  std::array<char, sizeof(Sent)> buffer = {};
  ASSERT_THAT(dcfs::ReadFuseDevice(kernel, buffer),
              IsOkAndHolds(buffer.size()));
  Sent sent = std::bit_cast<Sent>(buffer);
  EXPECT_THAT(sent.header.error, Eq(FUSE_NOTIFY_RETRIEVE));
  EXPECT_THAT(sent.retrieve.notify_unique & FUSE_UNIQUE_RESEND, Eq(0u));
  EXPECT_THAT(sent.retrieve.notify_unique % 2, Eq(0u));
  // chosen: more requests than a mount sees.
  EXPECT_THAT(sent.retrieve.notify_unique, Ge(uint64_t{1} << 62));
}

TEST_F(RingSlotTest, WithoutARingThereIsNoCommand) {
  co::FakeIo calls;
  calls.FinishAtOnce();
  co::Request<absl::Status> request(calls, slot_.Register());
  request.Start();
  EXPECT_THAT(request.result(), EndedWith(EOPNOTSUPP));
}

}  // namespace
}  // namespace fusewire

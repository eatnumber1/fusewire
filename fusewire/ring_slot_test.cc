// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The commands of a slot, against a stand-in for the kernel's side of the ring:
// it reads the entries that the kernel would, and writes a request where the
// slot said to.
#include "fusewire/ring_slot.h"

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <liburing/io_uring.h>
#include <linux/fuse.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/testonly/fake_io.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::Eq;
using ::testing::Optional;
using ::testing::SizeIs;

// chosen: distinct values, so that one read from the wrong place shows.
constexpr uint16_t kQueue = 3;
constexpr size_t kPayloadSize = 8192;
constexpr uint64_t kUnique = 42;
constexpr uint64_t kCommitId = 43;

// The kernel's side of one slot.
class FakeQueue final : public co::Io {
 public:
  std::optional<int> Submit(co::Operation &operation) override {
    operation_ = &operation;
    std::optional<co::RingEntry> entry = operation.Entry();
    if (!entry.has_value()) return operation.Call();
    entry_ = *entry;
    std::ranges::copy(
        entry_.command().first<sizeof(command_)>(),
        std::as_writable_bytes(bedrock::SpanOf(&command_, 1)).begin());
    if (entry_.sqe.cmd_op == FUSE_IO_URING_CMD_REGISTER) {
      std::span<const iovec> buffers = bedrock::SpanOf(
          // An entry holds an address as a number.
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          reinterpret_cast<const iovec *>(entry_.sqe.addr), entry_.sqe.len);
      headers_ = static_cast<fuse_uring_req_header *>(buffers[0].iov_base);
      payload_ = bedrock::SpanOf(static_cast<char *>(buffers[1].iov_base),
                                 buffers[1].iov_len);
    }
    return std::nullopt;
  }
  void Cancel(co::Operation &) override {}

  // Hands the slot a request.
  void Send(uint32_t opcode, uint64_t unique, std::string_view op_header,
            std::string_view payload) {
    fuse_in_header header = {};
    header.opcode = opcode;
    header.unique = unique;
    bedrock::Store(headers_->in_out, header);
    std::ranges::copy(op_header, std::span(headers_->op_in).begin());
    std::ranges::copy(payload, payload_.begin());
    headers_->ring_ent_in_out.commit_id = kCommitId;
    headers_->ring_ent_in_out.payload_sz =
        static_cast<uint32_t>(payload.size());
    operation_->Finish(0);
  }
  void Fail(int error) { operation_->Finish(-error); }

  const io_uring_sqe &entry() const { return entry_.sqe; }
  const fuse_uring_cmd_req &command() const { return command_; }
  std::span<const char> payload_buffer() const { return payload_; }
  fuse_out_header reply_header() const {
    return bedrock::Load<fuse_out_header>(headers_->in_out);
  }
  std::string_view reply() const {
    return {payload_.data(), headers_->ring_ent_in_out.payload_sz};
  }

 private:
  co::Operation *absl_nullable operation_ = nullptr;
  co::RingEntry entry_ = {};
  fuse_uring_cmd_req command_ = {};
  fuse_uring_req_header *absl_nullable headers_ = nullptr;
  std::span<char> payload_;
};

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

  // RingSlot::Serve awaits it where it calls it.
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-reference-coroutine-parameters)
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &slot) override {
    if (slot.header().opcode != FUSE_READLINK) {
      co_return bedrock::ErrnoToStatus(ENOENT, "served");
    }
    std::ranges::copy(kTarget, slot.reply_payload().begin());
    co_return kTarget.size();
  }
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

TEST_F(RingSlotTest, WithoutARingThereIsNoCommand) {
  co::FakeIo calls;
  calls.FinishAtOnce();
  co::Request<absl::Status> request(calls, slot_.Register());
  request.Start();
  EXPECT_THAT(request.result(), EndedWith(EOPNOTSUPP));
}

}  // namespace
}  // namespace fusewire

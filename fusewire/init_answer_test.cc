// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The answer to FUSE_INIT, on a socket that keeps the bounds of messages as the
// FUSE device does.
#include "fusewire/init_answer.h"

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/fuse_device.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::Field;
using ::testing::HasSubstr;

constexpr uint64_t kUnique = 2;
constexpr uint32_t kMinor = 45;  // Linux 6.18's.
constexpr uint64_t kOffered = FUSE_INIT_EXT | FUSE_MAX_PAGES | FUSE_ASYNC_READ |
                              FUSE_PARALLEL_DIROPS | FUSE_OVER_IO_URING;
constexpr int kHighBits = 32;

struct InitMessage {
  fuse_in_header header;
  fuse_init_in body;
};

struct InitReply {
  fuse_out_header header;
  fuse_init_out body;
};

class AnswerInitTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(auto ends,
                         bedrock::syscalls::socketpair(
                             AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0));
    kernel_ = std::move(ends.first);
    device_ = std::move(ends.second);
  }

  // Sends the kernel's INIT.
  void Offer(uint32_t minor, uint64_t flags) {
    InitMessage message = {};
    message.header.len = sizeof(message);
    message.header.opcode = FUSE_INIT;
    message.header.unique = kUnique;
    message.body.major = FUSE_KERNEL_VERSION;
    message.body.minor = minor;
    message.body.flags = static_cast<uint32_t>(flags);
    message.body.flags2 = static_cast<uint32_t>(flags >> kHighBits);
    std::array<struct iovec, 1> parts = {
        iovec{.iov_base = &message, .iov_len = sizeof(message)}};
    ASSERT_THAT(dcfs::WriteFuseDevice(kernel_, parts), IsOk());
  }

  // The reply, or EAGAIN's status if there is none.
  absl::StatusOr<InitReply> Reply() {
    std::array<char, sizeof(InitReply)> buffer = {};
    absl::StatusOr<size_t> size =
        bedrock::BackingRead(kernel_, buffer.data(), buffer.size());
    if (!size.ok()) return size.status();
    EXPECT_EQ(*size, sizeof(InitReply));
    return std::bit_cast<InitReply>(buffer);
  }

  const bedrock::FileDescriptor &device() const { return device_; }

  bedrock::FileDescriptor kernel_;
  bedrock::FileDescriptor device_;
};

// A choice of `pages` for a write, which grants FUSE_ASYNC_READ.
auto ChoosePages(uint16_t pages) {
  return [pages](
             const dcfs::InitOffer &offer) -> absl::StatusOr<dcfs::InitChoice> {
    dcfs::InitChoice choice = {.grants = dcfs::InitGrants(offer), .limits = {}};
    choice.grants.Grant(dcfs::InitFlag::kAsyncRead);
    choice.grants.Grant(dcfs::InitFlag::kMaxPages);
    choice.limits.max_pages = pages;
    choice.limits.max_write =
        static_cast<uint32_t>(pages * bedrock::syscalls::page_size());
    return choice;
  };
}

auto SizeIs(size_t bytes, bool exact) {
  return AllOf(Field("bytes", &PayloadSize::bytes, bytes),
               Field("exact", &PayloadSize::exact, exact));
}

TEST_F(AnswerInitTest, GrantsTheRingWithWhatTheFileSystemChose) {
  constexpr uint16_t kPages = 256;
  Offer(kMinor, kOffered);
  EXPECT_THAT(AnswerInit(device(), ChoosePages(kPages)),
              IsOkAndHolds(SizeIs(kPages * bedrock::syscalls::page_size(),
                                  /*exact=*/true)));
  ASSERT_OK_AND_ASSIGN(InitReply reply, Reply());
  EXPECT_EQ(reply.header.unique, kUnique);
  EXPECT_EQ(reply.header.error, 0);
  EXPECT_EQ(reply.header.len, sizeof(reply));
  EXPECT_EQ(reply.body.max_pages, kPages);
  EXPECT_EQ(reply.body.flags | uint64_t{reply.body.flags2} << kHighBits,
            FUSE_INIT_EXT | FUSE_MAX_PAGES | FUSE_ASYNC_READ |
                FUSE_PARALLEL_DIROPS | FUSE_OVER_IO_URING);
}

// The kernel refuses a slot below FUSE_MIN_READ_BUFFER, and one below the pages
// it lets a request have, 32 when the reply names none.
TEST_F(AnswerInitTest, ASlotIsNeverSmallerThanTheKernelsLeast) {
  Offer(kMinor, kOffered);
  EXPECT_THAT(
      AnswerInit(device(), ChoosePages(1)),
      IsOkAndHolds(SizeIs(std::max<size_t>(FUSE_MIN_READ_BUFFER,
                                           32 * bedrock::syscalls::page_size()),
                          /*exact=*/false)));
}

TEST_F(AnswerInitTest, ASlotHoldsAWriteLargerThanThePages) {
  constexpr uint32_t kMaxWrite = 1 << 20;
  Offer(kMinor, kOffered);
  EXPECT_THAT(
      AnswerInit(
          device(),
          [](const dcfs::InitOffer &offer) -> absl::StatusOr<dcfs::InitChoice> {
            return dcfs::InitChoice{.grants = dcfs::InitGrants(offer),
                                    .limits = {.max_write = kMaxWrite}};
          }),
      IsOkAndHolds(SizeIs(kMaxWrite, /*exact=*/true)));
}

TEST_F(AnswerInitTest, AnswersNothingWithoutTheRing) {
  Offer(kMinor, kOffered & ~FUSE_OVER_IO_URING);
  EXPECT_THAT(AnswerInit(device(), ChoosePages(1)),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("does not offer FUSE over io_uring")));
  EXPECT_THAT(Reply(), StatusIs(absl::StatusCode::kUnavailable));
}

TEST_F(AnswerInitTest, AnswersNothingWhenTheFileSystemRefuses) {
  Offer(kMinor, kOffered);
  EXPECT_THAT(
      AnswerInit(
          device(),
          [](const dcfs::InitOffer &) -> absl::StatusOr<dcfs::InitChoice> {
            return bedrock::FailedPreconditionErrorBuilder() << "refused";
          }),
      StatusIs(absl::StatusCode::kFailedPrecondition, "refused"));
  EXPECT_THAT(Reply(), StatusIs(absl::StatusCode::kUnavailable));
}

// The mount would wait for ever for an answer that never came.
// No proof: crux-llvm runs no system call. None tried.
TEST_F(AnswerInitTest, AnAnswerThatTheDeviceDoesNotTakeIsAFailure) {
  // A file that is open for reading alone gives the message, and takes none.
  ASSERT_OK_AND_ASSIGN(kernel_, bedrock::BackingOpenat(
                                    bedrock::DirFd::Cwd(), ::testing::TempDir(),
                                    O_TMPFILE | O_RDWR, S_IRUSR | S_IWUSR));
  ASSERT_OK_AND_ASSIGN(
      device_, bedrock::BackingOpenat(bedrock::DirFd::Cwd(),
                                      bedrock::ProcFdPath(kernel_), O_RDONLY));
  Offer(kMinor, kOffered);
  EXPECT_THAT(
      bedrock::GetErrnoFromStatus(AnswerInit(device_, ChoosePages(1)).status()),
      IsOkAndHolds(EBADF));
}

}  // namespace
}  // namespace fusewire

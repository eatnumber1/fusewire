// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The commands of a slot, against a stand-in for the kernel's side of the ring.
#include "fusewire/ring_slot.h"

#include <liburing/io_uring.h>
#include <linux/fuse.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/process.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/payload_pool.h"
#include "fusewire/testonly/fake_queue.h"
#include "fusewire/testonly/serving_slot.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/registered_buffer.h"
#include "ringwork/testonly/fake_io.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::Ge;
using ::testing::IsEmpty;
using ::testing::IsNull;
using ::testing::Optional;
using ::testing::SizeIs;

// chosen: distinct values, so that one read from the wrong place shows.
constexpr uint16_t kQueue = 3;
constexpr size_t kPayloadSize = 8192;
constexpr uint64_t kUnique = 42;
constexpr uint64_t kCommitId = FakeQueue::kCommitId;

// A status with the errno `error`.
auto Errno(int error) {
  return ::testing::ResultOf(&bedrock::GetErrnoFromStatus, IsOkAndHolds(error));
}

// What the result of a coroutine is that has ended with the errno `error`.
auto EndedWith(int error) { return Optional(Errno(error)); }

// Keeps what its slot tells it, and does nothing else.
class Keeper final : public SlotOwner {
 public:
  void Fetched(RingSlot &, const absl::Status &status) override {
    fetched_.push_back(status);
  }

  // The statuses of all Fetched, the oldest first.
  const std::vector<absl::Status> &fetched() const { return fetched_; }

 private:
  std::vector<absl::Status> fetched_;
};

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
  Keeper keeper_;
  RingSlot slot_{device_, kQueue, kPayloadSize, keeper_};
};

TEST_F(RingSlotTest, RegisterGivesTheKernelItsBuffers) {
  slot_.Fetch(queue_);
  EXPECT_THAT(queue_.entry().opcode, Eq(IORING_OP_URING_CMD));
  EXPECT_TRUE(IsOfTheDevice(queue_.entry()));
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_REGISTER));
  EXPECT_THAT(queue_.command().qid, Eq(kQueue));
  EXPECT_THAT(queue_.command().flags, Eq(0u));
  EXPECT_THAT(queue_.payload_buffer(), SizeIs(kPayloadSize));
  EXPECT_THAT(keeper_.fetched(), IsEmpty());
  queue_.Fail(EAGAIN);
  EXPECT_THAT(keeper_.fetched(), ElementsAre(Errno(EAGAIN)));
}

// The kernel copies a request to a page that it has not pinned, and a fork in
// that moment would have this process go on with another (bedrock/
// unforked_memory.h). What a child does not have, a fork did not touch. No
// proof tried: what a fork leaves out is the kernel's, whose code none here
// reads.
TEST_F(RingSlotTest, AChildDoesNotHaveThePayload) {
  slot_.Fetch(queue_);
  // The kernel only reads the address.
  void *payload = const_cast<char *>(queue_.payload_buffer().data());
  // Not fork(2), after which a sanitizer may start a thread in the child, and
  // that map memory in the hole.
  ASSERT_OK_AND_ASSIGN(pid_t child, bedrock::syscalls::clone3({}));
  if (child == 0) {
    unsigned char resident = 0;
    absl::Status mapped = bedrock::syscalls::mincore(payload, 1, &resident);
    bedrock::syscalls::_exit(bedrock::StatusToErrno(mapped) == ENOMEM ? 0 : 1);
  }
  int ended = -1;
  ASSERT_THAT(bedrock::syscalls::waitpid(child, &ended, 0),
              IsOkAndHolds(child));
  EXPECT_EQ(ended, 0) << bedrock::DescribeWaitStatus(ended);
  queue_.Fail(ENOTCONN);
}

// No proof tried: Fetch submits to ringwork and liburing, and the proofs have
// no stand-ins for those. That OfSize gives the errno is proved
// (bedrock/syscalls_proof/unforked_memory_proof_test.cc).
TEST_F(RingSlotTest, WithoutMemoryForThePayloadThereIsNoCommand) {
  RingSlot slot(device_, kQueue, std::numeric_limits<size_t>::max() / 2,
                keeper_);
  slot.Fetch(queue_);
  EXPECT_THAT(keeper_.fetched(), ElementsAre(Errno(ENOMEM)));
}

// No proof tried: see above.
TEST_F(RingSlotTest, ARequestIsRead) {
  slot_.Fetch(queue_);
  queue_.Send(FUSE_WRITE, kUnique, "op", "written");
  ASSERT_THAT(keeper_.fetched(), ElementsAre(IsOk()));
  EXPECT_THAT(slot_.header().opcode, Eq(FUSE_WRITE));
  EXPECT_THAT(slot_.header().unique, Eq(kUnique));
  EXPECT_THAT(std::string_view(slot_.op_header().data(), 2), Eq("op"));
  EXPECT_THAT(std::string_view(slot_.payload().data(), slot_.payload().size()),
              Eq("written"));
}

// Those of a slot whose queue has a pool.
class PooledRingSlotTest : public RingSlotTest {
 public:
  // chosen: not the first, which a forgotten place would be.
  static constexpr uint16_t kPlace = 5;

 protected:
  // chosen: not the first buffer.
  static constexpr size_t kOffset = 2 * kPayloadSize;

  void SetUp() override {
    RingSlotTest::SetUp();
    ASSERT_OK_AND_ASSIGN(PayloadPool pool,
                         PayloadPool::ForPayloadsOf(kPayloadSize));
    co::Request<absl::Status> given(queue_, pool.GiveTo(device_, kQueue));
    given.Start();
    queue_.Succeed();
    ASSERT_THAT(given.result(), Optional(IsOk()));
    pooled_ = std::make_unique<Pooled>(device_, std::move(pool), keeper_);
    pooled_->slot.Fetch(queue_);
  }

  struct Pooled {
    Pooled(const bedrock::FileDescriptor &device, PayloadPool given,
           SlotOwner &owner)
        : pool(std::move(given)), slot(device, kQueue, pool, kPlace, owner) {}

    PayloadPool pool;
    RingSlot slot;
  };

  absl_nullable std::unique_ptr<Pooled> pooled_;
};

// The whole `size` bytes at the slot's place.
auto PagesOf(size_t size) {
  using Pages = co::syscalls::RegisteredBuffer;
  return AllOf(Field("place", &Pages::place, PooledRingSlotTest::kPlace),
               Field("offset", &Pages::offset, 0),
               Field("size", &Pages::size, size));
}

// No proof tried, here and for the others of a pool: these are coroutines over
// ringwork and liburing, as above.
TEST_F(PooledRingSlotTest, RegisterGivesTheKernelItsPlaceAndNoPayload) {
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_REGISTER));
  EXPECT_THAT(queue_.command().qid, Eq(kQueue));
  EXPECT_THAT(queue_.command().ent_zero_copy_buf_index, Eq(kPlace));
  // The kernel refuses any other (fuse_uring_get_iovec_from_sqe, Linux v7.3).
  EXPECT_THAT(queue_.payload_buffer().data(), IsNull());
  EXPECT_THAT(queue_.payload_buffer(), IsEmpty());
  queue_.Fail(EAGAIN);
}

// No proof tried: see above.
TEST_F(PooledRingSlotTest, APayloadAndItsReplyAreInTheBufferOfTheRequest) {
  queue_.SendFromPool(FUSE_LOOKUP, kUnique, "name", kOffset);
  ASSERT_THAT(keeper_.fetched(), ElementsAre(IsOk()));
  EXPECT_THAT(pooled_->slot.pages(), Eq(std::nullopt));
  EXPECT_THAT(std::string_view(pooled_->slot.payload().data(),
                               pooled_->slot.payload().size()),
              Eq("name"));
  EXPECT_THAT(pooled_->slot.reply_payload().data(),
              Eq(&queue_.pool()[kOffset]));
  EXPECT_THAT(pooled_->slot.reply_payload(), SizeIs(kPayloadSize));
}

// No proof tried: see above.
TEST_F(PooledRingSlotTest, AReadIntoPagesHasNoBuffer) {
  fuse_read_in read = {};
  // chosen: larger than a buffer, which has no part in it.
  read.size = 2 * kPayloadSize;
  queue_.SendPages(FUSE_READ,
                   {reinterpret_cast<const char *>(&read), sizeof(read)},
                   /*size=*/0, /*offset=*/0);
  ASSERT_THAT(keeper_.fetched(), ElementsAre(IsOk()));
  EXPECT_THAT(pooled_->slot.payload(), IsEmpty());
  EXPECT_THAT(pooled_->slot.reply_payload(), IsEmpty());
  EXPECT_THAT(pooled_->slot.pages(), Optional(PagesOf(read.size)));
}

// No proof tried: see above.
TEST_F(PooledRingSlotTest, AWriteFromPagesHasABufferForItsReply) {
  constexpr uint32_t kSize = 100;
  queue_.SendPages(FUSE_WRITE, "", kSize, kOffset);
  ASSERT_THAT(keeper_.fetched(), ElementsAre(IsOk()));
  EXPECT_THAT(pooled_->slot.payload(), IsEmpty());
  EXPECT_THAT(pooled_->slot.reply_payload().data(),
              Eq(&queue_.pool()[kOffset]));
  EXPECT_THAT(pooled_->slot.pages(), Optional(PagesOf(kSize)));
}

// Answers a READLINK, and nothing else.
class ReadlinkServer final : public RequestServer {
 public:
  static constexpr std::string_view kTarget = "target";

  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &slot) override {
    payload_ = std::string(slot.payload().data(), slot.payload().size());
    if (slot.header().opcode != FUSE_READLINK) {
      co_return bedrock::ErrnoToStatus(ENOENT, "served");
    }
    std::ranges::copy(kTarget, slot.reply_payload().begin());
    co_return kTarget.size();
  }
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  // That of the last request.
  const std::string &payload() const { return payload_; }

 private:
  std::string payload_;
};

TEST_F(RingSlotTest, ServeRepliesToEachRequestUntilTheConnectionEnds) {
  ReadlinkServer server;
  ServingSlot serving(queue_, device_, kQueue, kPayloadSize, server);
  serving.Start();
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_REGISTER));

  queue_.Send(FUSE_READLINK, kUnique, "", "");
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_COMMIT_AND_FETCH));
  EXPECT_TRUE(IsOfTheDevice(queue_.entry()));
  EXPECT_THAT(queue_.command().qid, Eq(kQueue));
  EXPECT_THAT(queue_.command().commit_id, Eq(kCommitId));
  EXPECT_THAT(queue_.reply_header().unique, Eq(kUnique));
  EXPECT_THAT(queue_.reply_header().error, Eq(0));
  EXPECT_THAT(queue_.reply_header().len,
              Eq(sizeof(fuse_out_header) + ReadlinkServer::kTarget.size()));
  EXPECT_THAT(queue_.reply(), Eq(ReadlinkServer::kTarget));

  queue_.Send(FUSE_LOOKUP, kUnique + 1, "", "name");
  EXPECT_THAT(server.payload(), Eq("name"));
  EXPECT_THAT(queue_.reply_header().unique, Eq(kUnique + 1));
  EXPECT_THAT(queue_.reply_header().error, Eq(-ENOENT));
  EXPECT_THAT(queue_.reply_header().len, Eq(sizeof(fuse_out_header)));
  EXPECT_THAT(queue_.reply(), IsEmpty());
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
  co::Co<absl::Status> Forget(std::span<const dcfs::ForgetOne>) override {
    co_return absl::OkStatus();
  }

  void GoOn() { go_on_.Set(); }

 private:
  co::Event go_on_;
};

TEST_F(RingSlotTest, AnInterruptEndsItsRequestAloneWithEintr) {
  WaitingServer server;
  ServingSlot serving(queue_, device_, kQueue, kPayloadSize, server);
  serving.Start();
  queue_.Send(FUSE_LOOKUP, kUnique, "", "name");
  serving.slot().Interrupt(kUnique + 1);
  queue_.inbox().FinishAnswered();
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_REGISTER));

  serving.slot().Interrupt(kUnique);
  queue_.inbox().FinishAnswered();
  serving.Answer();
  EXPECT_THAT(queue_.entry().cmd_op, Eq(FUSE_IO_URING_CMD_COMMIT_AND_FETCH));
  EXPECT_THAT(queue_.reply_header().unique, Eq(kUnique));
  EXPECT_THAT(queue_.reply_header().error, Eq(-EINTR));

  // It comes too late, and the next request is not cancelled.
  serving.slot().Interrupt(kUnique);
  queue_.Send(FUSE_LOOKUP, kUnique + 1, "", "name");
  server.GoOn();
  queue_.inbox().FinishAnswered();
  serving.Answer();
  EXPECT_THAT(queue_.reply_header().unique, Eq(kUnique + 1));
  EXPECT_THAT(queue_.reply_header().error, Eq(0));
  queue_.Fail(ENOTCONN);
}

// As where a request waits on a list before its coroutine starts.
// No proof tried: it starts a coroutine, and crux-llvm runs none.
TEST_F(RingSlotTest, AnInterruptBeforeStartEndsItsRequestAlone) {
  WaitingServer server;
  slot_.Fetch(queue_);
  queue_.Send(FUSE_LOOKUP, kUnique, "", "name");
  ASSERT_THAT(keeper_.fetched(), ElementsAre(IsOk()));
  slot_.Interrupt(kUnique);
  EXPECT_FALSE(slot_.TakeReply());
  slot_.Start(queue_, server);
  EXPECT_TRUE(slot_.TakeReply());
  EXPECT_THAT(queue_.reply_header().error, Eq(-EINTR));
  // Once for each request.
  EXPECT_FALSE(slot_.TakeReply());
  // Ends it if the interrupt was lost.
  server.GoOn();
  queue_.inbox().FinishAnswered();

  WaitingServer next_server;
  slot_.Fetch(queue_);
  queue_.Send(FUSE_LOOKUP, kUnique + 1, "", "name");
  slot_.Start(queue_, next_server);
  EXPECT_FALSE(slot_.TakeReply());
  next_server.GoOn();
  queue_.inbox().FinishAnswered();
  EXPECT_TRUE(slot_.TakeReply());
  EXPECT_THAT(queue_.reply_header().error, Eq(0));
}

// Where the number lies is proved as ring_slot.cc compiles (static_assert).
// A proof that a reply leaves it there was not tried: it takes ringwork's way
// to prove a coroutine with an Io, which nothing here uses yet.
TEST_F(RingSlotTest, HasARequestFromBeforeServeSeesItUntilTheNext) {
  WaitingServer server;
  ServingSlot serving(queue_, device_, kQueue, kPayloadSize, server);
  serving.Start();
  RingSlot &slot = serving.slot();
  EXPECT_FALSE(slot.Has(kUnique));
  queue_.Send(FUSE_LOOKUP, kUnique, "", "name");
  EXPECT_TRUE(slot.Has(kUnique));
  EXPECT_FALSE(slot.Has(kUnique + 1));
  server.GoOn();
  queue_.inbox().FinishAnswered();
  serving.Answer();
  // The reply is on its way.
  EXPECT_TRUE(slot.Has(kUnique));
  queue_.Send(FUSE_LOOKUP, kUnique + 1, "", "name");
  EXPECT_FALSE(slot.Has(kUnique));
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
  ASSERT_THAT(bedrock::BackingRead(kernel, buffer.data(), buffer.size()),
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
  slot_.Fetch(calls);
  EXPECT_THAT(keeper_.fetched(), ElementsAre(Errno(EOPNOTSUPP)));
}

}  // namespace
}  // namespace fusewire

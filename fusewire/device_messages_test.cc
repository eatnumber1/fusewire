// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The messages of /dev/fuse, from a socket that keeps them apart as it does.
//
// formal/kernel_holds.tla proves the order of the steps for every order of a
// few threads. These check that the code takes those steps. crux-llvm cannot:
// it runs neither absl::Mutex, which ringwork's pool_lists.h is kept apart for,
// nor what a socket gives to a read(2).
#include "fusewire/device_messages.h"

#include <asm-generic/errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <sys/socket.h>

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
#include <tuple>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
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
#include "fusewire/testonly/serving_slot.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/io.h"
#include "ringwork/testonly/fake_io.h"
#include "ringwork/turns.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Gt;
using ::testing::Le;
using ::testing::Lt;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::SizeIs;

// chosen: distinct values, so that one in the wrong place shows.
constexpr size_t kPayloadSize = 8192;
constexpr uint64_t kNode = 5;
constexpr uint64_t kLookups = 6;
constexpr uint64_t kUnique = 42;
constexpr size_t kThreads = 2;
// chosen: several times what a thread serves in one go.
constexpr uint32_t kForgetsOfMany = 200;

// Writes down the forgets.
class ForgetRecorder final : public RequestServer {
 public:
  // Each node with its number of lookups.
  std::vector<std::pair<uint64_t, uint64_t>> forgets;
  // How many requests came.
  int requests = 0;
  // What it waits for after each part of the forgets, unless null.
  co::Event *absl_nullable go_on = nullptr;
  // What it returns if it does not wait.
  absl::Status status;

  bool ForgetsFirst(const RingSlot &) const override { return true; }
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &) override {
    ++requests;
    co_return bedrock::ErrnoToStatus(ENOSYS, "there is no ring here");
  }
  co::Co<absl::Status> Forget(
      std::span<const dcfs::ForgetOne> forgotten) override {
    for (const dcfs::ForgetOne &each : forgotten) {
      forgets.emplace_back(each.nodeid, each.nlookup);
    }
    if (go_on == nullptr) co_return status;
    co_return co_await go_on->Wait();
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
    ASSERT_THAT(messages_.Open(kThreads), IsOk());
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

  // Has it send `count` forgets as one.
  void SendBatch(uint32_t count) {
    std::string body = Raw(fuse_batch_forget_in{.count = count, .dummy = 0});
    for (uint64_t node = 0; node < count; ++node) {
      body += Raw(fuse_forget_one{.nodeid = kNode + node, .nlookup = 1});
    }
    Send(FUSE_BATCH_FORGET, body);
  }
  // How the call ends, on another thread than Serve's.
  std::optional<absl::Status> ServeThoseThere() {
    co::Request<absl::Status> request(io_, messages_.ServeThoseThere(1));
    request.Start();
    RunAll();
    return request.result();
  }

  // Goes on until all that is left waits for the kernel or for good.
  void RunAll() {
    while (io_.in_flight() > 0 || io_.turns().any_put_off()) RunOnce();
  }
  void RunOnce() {
    if (io_.in_flight() > 0) io_.Finish(0);
    io_.inbox().FinishAnswered();
    io_.turns().RunPutOff();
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
  co::Request<absl::Status> request(io_, messages_.Serve(0));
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
// ringwork and Abseil. That OfSize gives the errno is proved
// (bedrock/syscalls_proof/unforked_memory_proof_test.cc).
TEST_F(DeviceMessagesTest, WithoutMemoryItDoesNotOpen) {
  DeviceMessages messages(device_, std::numeric_limits<size_t>::max() / 2,
                          server_, [](uint64_t) {});
  EXPECT_THAT(bedrock::GetErrnoFromStatus(messages.Open(kThreads)),
              IsOkAndHolds(ENOMEM));
}

// No proof tried, as above.
TEST_F(DeviceMessagesTest, WithoutADeviceItDoesNotOpen) {
  bedrock::FileDescriptor none;
  DeviceMessages messages(none, kPayloadSize, server_, [](uint64_t) {});
  EXPECT_THAT(bedrock::GetErrnoFromStatus(messages.Open(kThreads)),
              IsOkAndHolds(EBADF));
}

TEST_F(DeviceMessagesTest, ACallerServesAllThatIsThere) {
  EXPECT_THAT(ServeThoseThere(), Optional(IsOk()));
  // chosen: more than the coroutine reads in one go.
  constexpr size_t kMany = 100;
  for (size_t i = 0; i < kMany; ++i) {
    Send(FUSE_FORGET, Raw(fuse_forget_in{.nlookup = kLookups}));
  }
  Send(FUSE_INTERRUPT, Raw(fuse_interrupt_in{.unique = kUnique + 1}));
  EXPECT_THAT(ServeThoseThere(), Optional(IsOk()));
  EXPECT_THAT(server_.forgets.size(), Eq(kMany));
  EXPECT_THAT(interrupted_, ElementsAre(kUnique + 1));
  kernel_ = bedrock::FileDescriptor();
  EXPECT_THAT(ServeThoseThere(),
              Optional(ResultOf(&bedrock::StatusToErrno, Eq(EIO))));
}

TEST_F(DeviceMessagesTest, ACallerWaitsForWhatAnotherThreadHasRead) {
  SendBatch(kForgetsOfMany);
  co::Request<absl::Status> reader(io_, messages_.Serve(0));
  reader.Start();
  ASSERT_THAT(server_.forgets.size(), AllOf(Gt(0), Lt(kForgetsOfMany)));

  co::FakeIo other;
  co::Request<absl::Status> caller(other, messages_.ServeThoseThere(1));
  co::Request<absl::Status> cancelled(other, messages_.ServeThoseThere(1));
  caller.Start();
  cancelled.Start();
  cancelled.Cancel();
  other.inbox().FinishAnswered();
  EXPECT_THAT(cancelled.result(),
              Optional(ResultOf(&bedrock::StatusToErrno, Eq(ECANCELED))));
  while (server_.forgets.size() < kForgetsOfMany) {
    EXPECT_THAT(caller.result(), Eq(std::nullopt));
    ASSERT_THAT(io_.in_flight(), Eq(1));
    io_.Finish(0);
    other.inbox().FinishAnswered();
  }
  EXPECT_THAT(caller.result(), Optional(IsOk()));
  kernel_ = bedrock::FileDescriptor();
  io_.Finish(0);
}

// It may have to do something all the same, as a FUSE_FORGET that comes as a
// request.
TEST_F(DeviceMessagesTest, ARequestThatIsCancelledAsItWaitsIsServed) {
  SendBatch(kForgetsOfMany);
  co::Request<absl::Status> reader(io_, messages_.Serve(0));
  reader.Start();
  AfterForgets in_order(server_, messages_, 1);
  co::FakeIo other;
  // Never started: only a slot for in_order to be asked about.
  ServingSlot slot(other, device_, 0, kPayloadSize, in_order);
  co::Request<absl::StatusOr<size_t>> request(other,
                                              in_order.Serve(slot.slot()));
  request.Start();
  EXPECT_THAT(server_.requests, Eq(0));
  request.Cancel();
  other.inbox().FinishAnswered();
  EXPECT_THAT(server_.requests, Eq(1));
  EXPECT_THAT(request.result(), Optional(::testing::Not(IsOk())));
  io_.FinishWith(0, -ENOMEM);
}

// Asks for the forgets on the thread of `io`.
struct Caller {
  Caller(co::Io &io, DeviceMessages &messages)
      : request(io, messages.ServeThoseThere(1)) {}
  co::Request<absl::Status> request;
};

TEST_F(DeviceMessagesTest, ACallerWaitsForAMessageThatIsBeingRead) {
  co::FakeIo other;
  // One for each message.
  std::vector<std::unique_ptr<Caller>> callers;
  DeviceMessages messages(device_, kPayloadSize, server_, [&](uint64_t) {
    callers.push_back(std::make_unique<Caller>(other, messages));
    callers.back()->request.Start();
    EXPECT_THAT(callers.back()->request.result(), Eq(std::nullopt));
  });
  ASSERT_THAT(messages.Open(kThreads), IsOk());
  for (bool loop : {true, false}) {
    Send(FUSE_INTERRUPT, Raw(fuse_interrupt_in{.unique = kUnique + 1}));
    co::Request<absl::Status> reader(
        io_, loop ? messages.Serve(0) : messages.ServeThoseThere(0));
    reader.Start();
    ASSERT_THAT(callers, SizeIs(1));
    other.inbox().FinishAnswered();
    EXPECT_THAT(callers.back()->request.result(), Optional(IsOk()));
    callers.clear();
    if (loop) io_.FinishWith(0, -ENOMEM);
  }
}

// No proof tried, as at the top.
TEST_F(DeviceMessagesTest, ACallerWaitsForWhatTheServerDoesAfterAForget) {
  co::Event go_on;
  server_.go_on = &go_on;
  Send(FUSE_FORGET, Raw(fuse_forget_in{.nlookup = kLookups}));
  co::Request<absl::Status> reader(io_, messages_.Serve(0));
  reader.Start();
  ASSERT_THAT(server_.forgets, SizeIs(1));
  co::FakeIo other;
  co::Request<absl::Status> caller(other, messages_.ServeThoseThere(1));
  caller.Start();
  // Nobody else has it.
  reader.Cancel();
  io_.inbox().FinishAnswered();
  EXPECT_THAT(reader.result(), Eq(std::nullopt));
  EXPECT_THAT(caller.result(), Eq(std::nullopt));
  go_on.Set();
  io_.inbox().FinishAnswered();
  RunAll();
  other.inbox().FinishAnswered();
  EXPECT_THAT(caller.result(), Optional(IsOk()));
  // As it was cancelled, once it waits for the device.
  EXPECT_THAT(reader.result(),
              Optional(ResultOf(&bedrock::StatusToErrno, Eq(ECANCELED))));
}

// No proof tried, as at the top.
TEST_F(DeviceMessagesTest, AServerThatFailsAfterAForgetGetsTheNext) {
  server_.status = bedrock::ErrnoToStatus(EUCLEAN, "a disk's");
  co::Request<absl::Status> reader(io_, messages_.Serve(0));
  reader.Start();
  for (size_t forgets : {size_t{1}, size_t{2}}) {
    Send(FUSE_FORGET, Raw(fuse_forget_in{.nlookup = kLookups}));
    io_.Finish(0);
    EXPECT_THAT(server_.forgets, SizeIs(forgets));
    ASSERT_THAT(io_.in_flight(), Eq(1));
  }
  io_.FinishWith(0, -ENOMEM);
}

TEST_F(DeviceMessagesTest, ABatchLetsOthersRunBetweenItsParts) {
  SendBatch(kForgetsOfMany);
  co::Request<absl::Status> request(io_, messages_.Serve(0));
  request.Start();
  EXPECT_THAT(server_.forgets.size(), AllOf(Gt(0), Lt(kForgetsOfMany)));
  io_.FinishWith(0, -ENOMEM);
  EXPECT_THAT(request.result(),
              Optional(ResultOf(&bedrock::StatusToErrno, Eq(ENOMEM))));
}

TEST_F(DeviceMessagesTest, ACallerLetsOthersRunBetweenThePartsOfABatch) {
  SendBatch(kForgetsOfMany);
  co::Request<absl::Status> caller(io_, messages_.ServeThoseThere(1));
  caller.Start();
  size_t part = server_.forgets.size();
  EXPECT_THAT(part, AllOf(Gt(0), Lt(kForgetsOfMany)));
  // Nobody else has the rest of the forgets.
  caller.Cancel();
  while (server_.forgets.size() < kForgetsOfMany) {
    size_t before = server_.forgets.size();
    EXPECT_THAT(caller.result(), Eq(std::nullopt));
    RunOnce();
    ASSERT_THAT(server_.forgets.size() - before, AllOf(Gt(0), Le(part)));
  }
  EXPECT_THAT(caller.result(), Optional(IsOk()));
}

TEST_F(DeviceMessagesTest, ACallerLetsOthersRunBetweenMessages) {
  // chosen: less than it serves in one go, and two of them are more.
  constexpr uint32_t kForgetsOfSome = 40;
  constexpr size_t kInOneGo = 64;
  constexpr uint32_t kBatches = 3;
  for (uint32_t i = 0; i < kBatches; ++i) SendBatch(kForgetsOfSome);
  co::Request<absl::Status> caller(io_, messages_.ServeThoseThere(1));
  caller.Start();
  EXPECT_THAT(server_.forgets.size(), Eq(kInOneGo));
  RunAll();
  EXPECT_THAT(caller.result(), Optional(IsOk()));
  EXPECT_THAT(server_.forgets.size(), Eq(kBatches * kForgetsOfSome));
}

TEST_F(DeviceMessagesTest, ACallerWaitsForAnotherOfItsThread) {
  SendBatch(kForgetsOfMany);
  SendBatch(kForgetsOfMany);
  co::Request<absl::Status> first(io_, messages_.ServeThoseThere(1));
  co::Request<absl::Status> second(io_, messages_.ServeThoseThere(1));
  co::Request<absl::Status> cancelled(io_, messages_.ServeThoseThere(1));
  first.Start();
  size_t of_first = server_.forgets.size();
  second.Start();
  cancelled.Start();
  EXPECT_THAT(server_.forgets.size(), Eq(of_first));
  cancelled.Cancel();
  io_.inbox().FinishAnswered();
  EXPECT_THAT(cancelled.result(),
              Optional(ResultOf(&bedrock::StatusToErrno, Eq(ECANCELED))));
  while (server_.forgets.size() < size_t{2} * kForgetsOfMany) {
    EXPECT_THAT(second.result(), Eq(std::nullopt));
    RunOnce();
  }
  EXPECT_THAT(first.result(), Optional(IsOk()));
  EXPECT_THAT(second.result(), Optional(IsOk()));
}

co::Co<unsigned> Same(unsigned value) { co_return value; }

// Hands its thread on `times` times, and then asks for the forgets.
co::Co<absl::Status> AskLate(DeviceMessages &messages, unsigned times) {
  for (unsigned i = 0; i < times; ++i) i = co_await Same(i);
  co_return co_await messages.ServeThoseThere(1);
}
// The same, once more.
co::Co<absl::Status> AskOneLater(DeviceMessages &messages, unsigned times) {
  co_return co_await AskLate(messages, times);
}

// Another may begin wherever the turn of the first one ends.
TEST_F(DeviceMessagesTest, ACallerThatIsPutOffKeepsItsPlace) {
  for (unsigned times = 0; times <= co::Turns::kHandovers; ++times) {
    server_.forgets.clear();
    Send(FUSE_FORGET, Raw(fuse_forget_in{.nlookup = kLookups}));
    SendBatch(kForgetsOfMany);
    // Each round of AskLate is two times.
    co::Request<absl::Status> first(
        io_, times % 2 == 0 ? AskLate(messages_, times / 2)
                            : AskOneLater(messages_, times / 2));
    co::Request<absl::Status> second(io_, messages_.ServeThoseThere(1));
    first.Start();
    second.Start();
    while (server_.forgets.size() <= kForgetsOfMany) {
      ASSERT_THAT(first.result(), Eq(std::nullopt)) << times;
      ASSERT_THAT(second.result(), Eq(std::nullopt)) << times;
      RunOnce();
    }
    RunAll();
    EXPECT_THAT(first.result(), Optional(IsOk()));
    EXPECT_THAT(second.result(), Optional(IsOk()));
  }
}

TEST_F(DeviceMessagesTest, ManyMessagesLetOthersRunBetweenThem) {
  // chosen: several times what it reads in one go.
  constexpr size_t kMany = 100;
  for (size_t i = 0; i < kMany; ++i) {
    Send(FUSE_FORGET, Raw(fuse_forget_in{.nlookup = kLookups}));
  }
  co::Request<absl::Status> request(io_, messages_.Serve(0));
  request.Start();
  // It waits, though the device has more.
  EXPECT_THAT(server_.forgets.size(), AllOf(Gt(0), Lt(kMany)));
  for (size_t before = 0; server_.forgets.size() < kMany;) {
    ASSERT_THAT(server_.forgets.size(), Gt(before));
    before = server_.forgets.size();
    RunOnce();
  }
  kernel_ = bedrock::FileDescriptor();
  RunAll();
}

TEST_F(DeviceMessagesTest, ARequestThatBelongsOnARingIsAnsweredEio) {
  Send(FUSE_GETATTR, Raw(fuse_getattr_in{}));
  // One that the decoder refuses, too.
  Send(FUSE_OPEN, "");
  co::Request<absl::Status> request(io_, messages_.Serve(0));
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
  co::Request<absl::Status> request(io_, messages_.Serve(0));
  request.Start();
  io_.FinishWith(0, -ENOMEM);
  EXPECT_THAT(request.result(),
              Optional(ResultOf(&bedrock::StatusToErrno, Eq(ENOMEM))));
}

}  // namespace
}  // namespace fusewire

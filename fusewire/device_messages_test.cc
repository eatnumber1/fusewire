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
#include <sys/poll.h>
#include <sys/resource.h>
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
#include "bedrock/thread.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/queued_first.h"
#include "fusewire/ring_slot.h"
#include "fusewire/testonly/refuse_writes.h"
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
using ::testing::IsEmpty;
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

  bool ForgetsFirst(const SlotRequest &) const override { return true; }
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest &) override {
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
  // How the thread's reading ends.
  std::optional<absl::Status> Serve() {
    co::Request<absl::Status> request(io_, messages_.Serve(0));
    request.Start();
    RunAll();
    return request.result();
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
  std::vector<int> failures_;
  bedrock::FileDescriptor kernel_;
  bedrock::FileDescriptor device_;
  ForgetRecorder server_;
  DeviceMessages messages_{
      device_, kPayloadSize, server_,
      [this](uint64_t unique) { interrupted_.push_back(unique); },
      [this](const absl::Status &status) {
        failures_.push_back(bedrock::StatusToErrno(status));
      }};
  co::FakeIo io_;
};

TEST_F(DeviceMessagesTest, ReadsAllThatIsThereAndThenWaits) {
  fuse_forget_in one = {.nlookup = kLookups};
  Send(FUSE_FORGET, Raw(one));
  fuse_batch_forget_in two = {.count = 2, .dummy = 0};
  Send(FUSE_BATCH_FORGET,
       Raw(two) + Raw(fuse_forget_one{.nodeid = kNode + 1, .nlookup = 1}) +
           Raw(fuse_forget_one{.nodeid = kNode + 2, .nlookup = 2}));
  DeviceReader reader(device_, messages_, 0);
  reader.Continue(io_);
  ASSERT_THAT(io_.in_flight(), Eq(1));
  io_.FinishWith(0, POLLIN);
  reader.Continue(io_);
  EXPECT_THAT(server_.forgets,
              ElementsAre(Pair(kNode, kLookups), Pair(kNode + 1, 1),
                          Pair(kNode + 2, 2)));
  ASSERT_THAT(io_.in_flight(), Eq(1));

  // An interrupt leaves it waiting, like a forget.
  Send(FUSE_INTERRUPT, Raw(fuse_interrupt_in{.unique = kUnique + 1}));
  io_.FinishWith(0, POLLIN);
  reader.Continue(io_);
  EXPECT_THAT(interrupted_, ElementsAre(kUnique + 1));
  ASSERT_THAT(io_.in_flight(), Eq(1));
  Send(FUSE_FORGET, Raw(one));
  io_.FinishWith(0, POLLIN);
  reader.Continue(io_);
  EXPECT_THAT(server_.forgets.size(), Eq(4));
  EXPECT_THAT(reader.ended(), IsOk());

  kernel_ = bedrock::FileDescriptor();
  io_.FinishWith(0, POLLIN);
  reader.Continue(io_);
  EXPECT_THAT(bedrock::StatusToErrno(reader.ended()), Eq(EIO));
  EXPECT_FALSE(reader.in_flight());
}

// A thread that is to block must know whether a message has woken it, or nobody
// reads that. No proof tried, as below.
TEST_F(DeviceMessagesTest, AWaitCanBeCancelledAndSaysIfAMessageCameFirst) {
  DeviceReader reader(device_, messages_, 0);
  reader.CancelWait(io_);
  reader.Continue(io_);
  reader.CancelWait(io_);
  ASSERT_TRUE(io_.cancelled(0));
  EXPECT_TRUE(reader.waits());
  io_.FinishWith(0, -ECANCELED);
  EXPECT_FALSE(reader.waits());
  EXPECT_FALSE(reader.woken());

  reader.Continue(io_);
  size_t served = 0;
  // The kernel may have woken it, and no other, and say that it was cancelled.
  for (int answer : {POLLIN, -ECANCELED}) {
    EXPECT_TRUE(reader.waits());
    SendBatch(kForgetsOfMany);
    reader.CancelWait(io_);
    io_.FinishWith(0, answer);
    EXPECT_FALSE(reader.waits());
    EXPECT_TRUE(reader.woken()) << answer;
    // It does not wait while it serves.
    reader.Continue(io_);
    EXPECT_FALSE(reader.waits());
    EXPECT_TRUE(reader.in_flight());
    RunAll();
    reader.Continue(io_);
    served += kForgetsOfMany;
    EXPECT_THAT(server_.forgets, SizeIs(served));
  }
  EXPECT_TRUE(reader.waits());

  // Where it can't tell, somebody has to read.
  ASSERT_OK_AND_ASSIGN(rlimit files,
                       bedrock::syscalls::getrlimit(RLIMIT_NOFILE));
  ASSERT_THAT(bedrock::syscalls::setrlimit(
                  RLIMIT_NOFILE, {.rlim_cur = 0, .rlim_max = files.rlim_max}),
              IsOk());
  io_.FinishWith(0, -ECANCELED);
  ASSERT_THAT(bedrock::syscalls::setrlimit(RLIMIT_NOFILE, files), IsOk());
  EXPECT_TRUE(reader.woken());
}

// The threads of a CPU leave a message to each other when they make a call. No
// proof tried, as below.
TEST_F(DeviceMessagesTest, AMessageCanBeLeftToAnotherThread) {
  DeviceReader reader(device_, messages_, 0);
  reader.Continue(io_);
  SendBatch(kForgetsOfMany);
  io_.FinishWith(0, POLLIN);
  reader.LeaveToOthers();
  reader.Continue(io_);
  EXPECT_FALSE(reader.serves());
  EXPECT_TRUE(reader.waits());

  // It reads though its wait goes on.
  reader.ReadNext();
  reader.Continue(io_);
  EXPECT_TRUE(reader.serves());
  // One more that is left to it does not end what it serves.
  reader.ReadNext();
  EXPECT_FALSE(reader.woken());
  reader.Continue(io_);
  RunAll();
  reader.Continue(io_);
  EXPECT_THAT(server_.forgets, SizeIs(kForgetsOfMany));
  EXPECT_FALSE(reader.serves());
  EXPECT_TRUE(reader.woken());

  SendBatch(kForgetsOfMany);
  reader.Continue(io_);
  RunAll();
  reader.Continue(io_);
  EXPECT_THAT(server_.forgets, SizeIs(2 * kForgetsOfMany));
  EXPECT_FALSE(reader.woken());
  EXPECT_TRUE(reader.waits());
  reader.CancelWait(io_);
  io_.FinishWith(0, -ECANCELED);
}

// No proof tried: the proofs have no stand-ins for what this class is made of,
// ringwork and Abseil. That OfSize gives the errno is proved
// (bedrock/syscalls_proof/unforked_memory_proof_test.cc).
TEST_F(DeviceMessagesTest, WithoutMemoryItDoesNotOpen) {
  DeviceMessages messages(
      device_, std::numeric_limits<size_t>::max() / 2, server_, [](uint64_t) {},
      [](const absl::Status &) {});
  EXPECT_THAT(bedrock::GetErrnoFromStatus(messages.Open(kThreads)),
              IsOkAndHolds(ENOMEM));
}

// No proof tried, as above.
TEST_F(DeviceMessagesTest, WithoutADeviceItDoesNotOpen) {
  bedrock::FileDescriptor none;
  DeviceMessages messages(
      none, kPayloadSize, server_, [](uint64_t) {},
      [](const absl::Status &) {});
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
  EXPECT_THAT(reader.result(), Optional(IsOk()));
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

// Has every request wait for those before it.
class LastServer final : public RequestServer {
 public:
  bool AfterQueued(const SlotRequest & /*slot*/) const override { return true; }
  bool wants_order() const override { return true; }
  co::Co<absl::Status> Forget(
      std::span<const dcfs::ForgetOne> /*forgets*/) override {
    co_return absl::OkStatus();
  }
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest & /*slot*/) override {
    ++requests;
    co_return size_t{0};
  }
  int requests = 0;
};

// formal/ring_wait.tla has no forgets, for which a request may wait once it has
// come. No proof tried: crux-llvm runs no coroutine.
TEST_F(DeviceMessagesTest, ARequestWaitsForOneThatWaitsForForgets) {
  SendBatch(kForgetsOfMany);
  QueuedFirst queued;
  LastServer last;
  AfterForgets before(server_, messages_, 1, &queued);
  AfterForgets after(last, messages_, 1, &queued);
  // Never started: only slots to be asked about.
  ServingSlot one(io_, device_, 0, kPayloadSize, before);
  ServingSlot other(io_, device_, 0, kPayloadSize, after);
  co::Request<absl::StatusOr<size_t>> first(io_, before.Serve(one.slot()));
  co::Request<absl::StatusOr<size_t>> second(io_, after.Serve(other.slot()));
  second.Start();
  first.Start();
  auto shown = [](size_t) { return true; };
  ASSERT_TRUE(queued.WantsMark(shown));
  queued.MarkSent();
  queued.MarkIsBack(1, shown, [](size_t) { ADD_FAILURE() << "It is shown."; });
  queued.LetGo();
  while (server_.requests == 0) {
    ASSERT_THAT(last.requests, Eq(0));
    RunOnce();
  }
  RunAll();
  EXPECT_THAT(last.requests, Eq(1));
}

// The model has a queue that is given up (ring_wait_full_test), but no cancel
// of one request alone. No proof tried, as above.
TEST_F(DeviceMessagesTest, ARequestThatWaitsForOthersCanBeCancelled) {
  QueuedFirst queued;
  LastServer last;
  AfterForgets after(last, messages_, 1, &queued);
  ServingSlot slot(io_, device_, 0, kPayloadSize, after);
  co::Request<absl::StatusOr<size_t>> request(io_, after.Serve(slot.slot()));
  request.Start();
  EXPECT_TRUE(queued.any());
  EXPECT_THAT(last.requests, Eq(0));
  request.Cancel();
  io_.inbox().FinishAnswered();
  EXPECT_THAT(last.requests, Eq(1));
  EXPECT_FALSE(queued.any());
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
  DeviceMessages messages(
      device_, kPayloadSize, server_,
      [&](uint64_t) {
        callers.push_back(std::make_unique<Caller>(other, messages));
        callers.back()->request.Start();
        EXPECT_THAT(callers.back()->request.result(), Eq(std::nullopt));
      },
      [](const absl::Status &) {});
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
    EXPECT_THAT(reader.result(), Optional(IsOk()));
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
  EXPECT_THAT(reader.result(), Optional(IsOk()));
}

// No proof tried, as at the top.
TEST_F(DeviceMessagesTest, AServerThatFailsAfterAForgetGetsTheNext) {
  server_.status = bedrock::ErrnoToStatus(EUCLEAN, "a disk's");
  for (int i = 0; i < 2; ++i) {
    Send(FUSE_FORGET, Raw(fuse_forget_in{.nlookup = kLookups}));
  }
  EXPECT_THAT(Serve(), Optional(IsOk()));
  EXPECT_THAT(server_.forgets, SizeIs(2));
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
  EXPECT_THAT(request.result(), Optional(IsOk()));
  EXPECT_THAT(failures_, IsEmpty());
}

// The kernel says ENOENT once it has ended the request, so no program waits.
// That any other error ends the connection is RingServerTest's.
// No proof: crux-llvm runs no system call and no seccomp filter. None tried.
TEST_F(DeviceMessagesTest, ARefusalThatNobodyWaitsForIsNoFailure) {
  Send(FUSE_GETATTR, Raw(fuse_getattr_in{}));
  ASSERT_THAT(bedrock::Thread::Start({.name = "refused"},
                                     [this] {
                                       ASSERT_THAT(RefuseWrites(ENOENT),
                                                   IsOk());
                                       EXPECT_THAT(Serve(), Optional(IsOk()));
                                     }),
              IsOk());
  EXPECT_THAT(failures_, IsEmpty());
  // It was not sent, so the filter was there.
  std::array<char, sizeof(fuse_out_header)> reply = {};
  EXPECT_THAT(
      bedrock::GetErrnoFromStatus(
          bedrock::BackingRead(kernel_, reply.data(), reply.size()).status()),
      IsOkAndHolds(EAGAIN));
}

TEST_F(DeviceMessagesTest, AWaitThatFailsEndsIt) {
  DeviceReader reader(device_, messages_, 0);
  reader.Continue(io_);
  io_.FinishWith(0, -ENOMEM);
  reader.Continue(io_);
  EXPECT_THAT(bedrock::StatusToErrno(reader.ended()), Eq(ENOMEM));
  EXPECT_FALSE(reader.in_flight());

  // No kernel with FUSE over io_uring lacks the poll.
  io_.FinishAtOnce();
  DeviceReader without(device_, messages_, 0);
  without.Continue(io_);
  EXPECT_THAT(bedrock::StatusToErrno(without.ended()), Eq(EOPNOTSUPP));
}

// Without this nobody would read the forgets and the interrupts any more, and
// nobody would hear of that.
// No proof: crux-llvm runs no system call. None tried.
TEST_F(DeviceMessagesTest, AReadThatFailsEndsIt) {
  // A socket says ECONNRESET if the other end goes with something unread.
  ASSERT_THAT(bedrock::BackingWrite(device_, "x", 1), IsOkAndHolds(1));
  kernel_ = bedrock::FileDescriptor();
  DeviceReader reader(device_, messages_, 0);
  reader.Continue(io_);
  io_.FinishWith(0, POLLIN);
  reader.Continue(io_);
  EXPECT_THAT(bedrock::StatusToErrno(reader.ended()), Eq(ECONNRESET));
  EXPECT_FALSE(reader.in_flight());
}

}  // namespace
}  // namespace fusewire

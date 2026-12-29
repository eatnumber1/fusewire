// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/transfer.h"

#include <cerrno>
#include <cstddef>
#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/registered_buffer.h"
#include "ringwork/testonly/fake_io.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::testing::Eq;
using Size = absl::StatusOr<size_t>;

class TransferTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string path = ::testing::TempDir() + "/transfer.XXXXXX";
    ASSERT_OK_AND_ASSIGN(file_, bedrock::syscalls::mkstemp(path));
    ASSERT_THAT(bedrock::BackingPwrite(file_, kText.data(), kText.size(), 0),
                IsOkAndHolds(Eq(kText.size())));
    io_.FinishAtOnce();
  }
  // What `task` gives on a thread without a ring.
  Size ResultOf(co::Co<Size> task) {
    co::Request<Size> request(io_, co::Co<Size>(task.Release()));
    request.Start();
    return request.result().value_or(absl::InternalError("It has not ended"));
  }

  static constexpr std::string_view kText = "hello";

  bedrock::FileDescriptor file_;
  co::FakeIo io_;
};

// No proof tried, here and below: it is the kernel that moves the bytes.
TEST_F(TransferTest, PartsOfWhatIsCopiedAreReadAndWritten) {
  std::string memory = "abcdefgh";
  ReadTransfer into(memory);
  EXPECT_THAT(into.size(), Eq(memory.size()));
  // The file ends before the data does.
  EXPECT_THAT(ResultOf(into.After(2).ReadFrom(file_, 1)), IsOkAndHolds(Eq(4u)));
  EXPECT_THAT(memory, Eq("abellogh"));
  WriteTransfer data(memory);
  EXPECT_THAT(ResultOf(data.After(6).WriteTo(file_, 1)), IsOkAndHolds(Eq(2u)));
  std::string text(kText.size(), ' ');
  ASSERT_THAT(bedrock::BackingPread(file_, text.data(), text.size(), 0),
              IsOkAndHolds(Eq(text.size())));
  EXPECT_THAT(text, Eq("hghlo"));
}

// What a ring does with them is in ringwork/registered_buffer_test.cc.
// No proof tried: see above.
TEST_F(TransferTest, WhatIsInPagesIsLeftToTheRing) {
  constexpr co::syscalls::RegisteredBuffer kPages = {.size = kText.size()};
  auto error_of = [this](co::Co<Size> task) {
    return bedrock::StatusToErrno(
        ResultOf(co::Co<Size>(task.Release())).status());
  };
  EXPECT_THAT(ReadTransfer(kPages).After(1).size(), Eq(kText.size() - 1));
  EXPECT_THAT(error_of(ReadTransfer(kPages).ReadFrom(file_, 0)),
              Eq(EOPNOTSUPP));
  EXPECT_THAT(error_of(WriteTransfer(kPages).WriteTo(file_, 0)),
              Eq(EOPNOTSUPP));
}

}  // namespace
}  // namespace fusewire

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// No proof tried for the cases of this file: each is about what the kernel asks
// for, and its comment says why.

#include "bedrock/syscalls.h"
#include "examples/loopback/guest/testonly/loopback_fixtures.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace loopback {
namespace {

// No proof is possible: it is about what the kernel asks for.
TEST_F(LoopbackSetidTest, AWriteByAUserTakesThemAwayByTheServer) {
  auto write = [](const FileDescriptor &file) {
    return syscalls::pwrite(file, "P", 1, 0).status();
  };
  EXPECT_THAT(ModeAfter(Alice(), write), IsOkAndHolds(kWithoutSetids));
  EXPECT_THAT(ModeAfter(Root(), write), IsOkAndHolds(kSetids));
}

}  // namespace
}  // namespace loopback

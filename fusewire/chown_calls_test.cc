// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/chown_calls.h"

#include <sys/syscall.h>

#include <cstdint>
#include <limits>

#include "gtest/gtest.h"

namespace dcfs {
namespace {

constexpr uint64_t kSame = std::numeric_limits<uint32_t>::max();
constexpr uint64_t kSame16 = std::numeric_limits<uint16_t>::max();

TEST(ChownCallsTest, AChownThatNamesNeitherAnOwnerNorAGroup) {
  EXPECT_TRUE(
      IsAChownOfNobodyNew({.number = SYS_fchown, .args = {0, kSame, kSame}}));
  // The kernel takes 32 bits of an id.
  EXPECT_TRUE(IsAChownOfNobodyNew(
      {.number = SYS_fchown, .args = {0, UINT64_MAX, kSame}}));
  EXPECT_TRUE(IsAChownOfNobodyNew(
      {.number = SYS_fchownat, .args = {0, 0, kSame, kSame}}));
}

TEST(ChownCallsTest, AChownThatNamesOneOfThem) {
  EXPECT_FALSE(
      IsAChownOfNobodyNew({.number = SYS_fchown, .args = {0, 0, kSame}}));
  EXPECT_FALSE(
      IsAChownOfNobodyNew({.number = SYS_fchown, .args = {0, kSame, 0}}));
  // In fchownat(2) the ids come one argument later.
  EXPECT_FALSE(IsAChownOfNobodyNew(
      {.number = SYS_fchownat, .args = {kSame, kSame, 0, 0}}));
}

TEST(ChownCallsTest, AnotherCallWithTheArgumentsOfOne) {
  EXPECT_FALSE(
      IsAChownOfNobodyNew({.number = SYS_write, .args = {0, kSame, kSame}}));
  EXPECT_FALSE(IsAChownOfNobodyNew({.number = -1, .args = {}}));
}

#ifdef __x86_64__
// i386's chown is call 182 with 16-bit ids and 212 with 32-bit ones.
TEST(ChownCallsTest, AnI386ProgramsChown) {
  EXPECT_TRUE(
      IsAChownOfNobodyNew({.number = 182, .args = {0, kSame16, kSame16}}));
  EXPECT_TRUE(IsAChownOfNobodyNew({.number = 212, .args = {0, kSame, kSame}}));
  EXPECT_FALSE(
      IsAChownOfNobodyNew({.number = 212, .args = {0, kSame16, kSame16}}));
}
#endif

}  // namespace
}  // namespace dcfs

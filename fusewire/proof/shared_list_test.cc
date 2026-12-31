// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/shared_list.h"

#include <array>
#include <cstddef>
#include <cstdint>

#include "bedrock/proof/proved_test.h"
#include "fusewire/proof/shared_slots.h"
#include "gtest/gtest.h"

namespace fusewire {
namespace {

using ::bedrock::Any32UpTo;

// The nodes beside the two that each list may have.
constexpr size_t kLater = 4;
constexpr size_t kEarlier = 5;
constexpr size_t kOther = 6;
// Of 0 to 2 elements in each of two lists, how many cases there are.
constexpr uint32_t kLengths = 3;
constexpr uint32_t kCases = kLengths * kLengths;

// Lists that have 0 to 2 elements. The first was in use before.
void KeepsTheOrder(size_t in_first, size_t in_second) {
  std::array<SharedSlot, kSharedSlots> &nodes = g_shared_slots;
  SharedList first;
  SharedList second;
  first.Add(nodes[kEarlier]);
  EXPECT_EQ(first.Take(), &nodes[kEarlier]);
  for (size_t i = 0; i < in_first; ++i) first.Add(nodes[i]);
  for (size_t i = 0; i < in_second; ++i) second.Add(nodes[2 + i]);
  SOMETIMES(in_first == 0 && in_second == 2);
  SOMETIMES(in_first == 2 && in_second == 0);
  SOMETIMES(in_first == 2 && in_second == 2);
  EXPECT_EQ(first.empty(), in_first == 0);
  first.Append(second);
  EXPECT_TRUE(second.empty());
  EXPECT_EQ(second.Take(), nullptr);
  // What comes later is behind all of them, and in one list alone.
  first.Add(nodes[kLater]);
  second.Add(nodes[kOther]);
  for (size_t i = 0; i < in_first; ++i) EXPECT_EQ(first.Take(), &nodes[i]);
  for (size_t i = 0; i < in_second; ++i) {
    EXPECT_EQ(first.Take(), &nodes[2 + i]);
  }
  EXPECT_EQ(first.Take(), &nodes[kLater]);
  EXPECT_EQ(first.Take(), nullptr);
  EXPECT_TRUE(first.empty());
  EXPECT_EQ(second.Take(), &nodes[kOther]);
}

// The lengths are constants to crux, which cannot follow the links otherwise.
PROVED_TEST(SharedListProof, KeepsTheOrder) {
  uint32_t chosen = Any32UpTo("lengths", kCases - 1);
  for (uint32_t lengths = 0; lengths < kCases; ++lengths) {
    if (lengths == chosen) {
      KeepsTheOrder(lengths % kLengths, lengths / kLengths);
    }
  }
}

}  // namespace
}  // namespace fusewire

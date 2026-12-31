// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// SharedList without its links, for the proofs of CpuShare: with the links,
// crux has to follow each pointer to each slot that it can be, and has not
// enough memory. Here a list is a number, `first_`: a digit of 4 bits for each
// element, its place in g_shared_slots and 1, the oldest in the lowest digit.
// `last_` counts them. So it is null when empty, as the header has it. The same
// test, SharedListProof.KeepsTheOrder, is proved of the real list and of this
// one.
#include <cstddef>
#include <cstdint>

#include "absl/base/nullability.h"
#include "fusewire/proof/shared_slots.h"
#include "fusewire/shared_list.h"

namespace fusewire {
namespace {

// chosen: enough bits for each place in g_shared_slots and 1.
constexpr uint64_t kDigit = 4;
constexpr uint64_t kLowest = (uint64_t{1} << kDigit) - 1;
static_assert(kSharedSlots <= kLowest);

uint64_t Number(const SharedSlot *absl_nullable kept) {
  return reinterpret_cast<uint64_t>(kept);
}

SharedSlot *absl_nullable Kept(uint64_t number) {
  // NOLINTNEXTLINE(performance-no-int-to-ptr): nothing follows it.
  return reinterpret_cast<SharedSlot *>(number);
}

}  // namespace

void SharedList::Add(SharedSlot &slot) {
  uint64_t place = static_cast<uint64_t>(&slot - g_shared_slots.data());
  uint64_t count = Number(last_);
  first_ = Kept(Number(first_) | ((place + 1) << (kDigit * count)));
  last_ = Kept(count + 1);
}

SharedSlot *absl_nullable SharedList::Take() {
  uint64_t all = Number(first_);
  if (all == 0) return nullptr;
  first_ = Kept(all >> kDigit);
  last_ = Kept(Number(last_) - 1);
  return &g_shared_slots[(all & kLowest) - 1];
}

void SharedList::Append(SharedList &others) {
  uint64_t count = Number(last_);
  first_ = Kept(Number(first_) | (Number(others.first_) << (kDigit * count)));
  last_ = Kept(count + Number(others.last_));
  others.first_ = nullptr;
  others.last_ = nullptr;
}

}  // namespace fusewire

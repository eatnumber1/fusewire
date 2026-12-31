// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/shared_list.h"

#include "absl/base/nullability.h"

namespace fusewire {

void SharedList::Add(SharedSlot &slot) {
  slot.next = nullptr;
  (first_ == nullptr ? first_ : last_->next) = &slot;
  last_ = &slot;
}

SharedSlot *absl_nullable SharedList::Take() {
  SharedSlot *slot = first_;
  if (slot != nullptr) first_ = slot->next;
  return slot;
}

void SharedList::Append(SharedList &others) {
  if (others.empty()) return;
  (first_ == nullptr ? first_ : last_->next) = others.first_;
  last_ = others.last_;
  others.first_ = nullptr;
}

}  // namespace fusewire

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The lists of slots that the ring threads of a CPU share (cpu_share.h).
#ifndef FUSEWIRE_SHARED_LIST_H_
#define FUSEWIRE_SHARED_LIST_H_

#include "absl/base/nullability.h"

namespace fusewire {

// The base of what is listed. It is in one SharedList at most.
struct SharedSlot {
  SharedSlot *absl_nullable next = nullptr;
};

// The oldest first, linked through its elements, so that it allocates nothing
// (@bedrock//tools/bounded).
class SharedList {
 public:
  // `slot` is in no list.
  void Add(SharedSlot &slot);
  // Takes the oldest, if there is one.
  SharedSlot *absl_nullable Take();
  // Moves all of `others`, which is then empty, behind what is here, in their
  // order.
  void Append(SharedList &others);
  bool empty() const { return first_ == nullptr; }

 private:
  friend class CpuShare;  // ForEachArrived

  SharedSlot *absl_nullable first_ = nullptr;
  // Of no meaning while this is empty.
  SharedSlot *absl_nullable last_ = nullptr;
};

}  // namespace fusewire

#endif  // FUSEWIRE_SHARED_LIST_H_

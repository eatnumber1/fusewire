// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/testonly/serving_slot.h"

#include "absl/status/status.h"
#include "fusewire/ring_slot.h"

namespace fusewire {

void ServingSlot::Fetched(RingSlot &slot, const absl::Status &status) {
  if (!status.ok()) {
    result_ = status;
    return;
  }
  slot.Start(io_, server_);
  Answer();
}

void ServingSlot::Answer() {
  if (slot_.TakeReply()) slot_.Fetch(io_);
}

}  // namespace fusewire

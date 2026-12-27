// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/testonly/fake_queue.h"

#include "ringwork/io.h"

namespace fusewire {

// The kernel cannot cancel a slot's commands.
void FakeQueue::Cancel(co::Operation &) {}

}  // namespace fusewire

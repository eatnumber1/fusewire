// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The slots that the proofs of SharedList and CpuShare list. The stand-in of
// SharedList (proof_only/shared_list_stand_in.cc) keeps their numbers.
#ifndef FUSEWIRE_PROOF_SHARED_SLOTS_H_
#define FUSEWIRE_PROOF_SHARED_SLOTS_H_

#include <array>
#include <cstddef>

#include "fusewire/shared_list.h"

namespace fusewire {

// chosen: what cpu_share_test.cc has, five lists of two and a no-op.
inline constexpr size_t kSharedSlots = 11;

inline std::array<SharedSlot, kSharedSlots> g_shared_slots;

}  // namespace fusewire

#endif  // FUSEWIRE_PROOF_SHARED_SLOTS_H_

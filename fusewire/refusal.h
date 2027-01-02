// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_REFUSAL_H_
#define FUSEWIRE_REFUSAL_H_

#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "bedrock/fd.h"
#include "fusewire/fuse_wire.h"

namespace fusewire {

// Answers a request that should have come to a ring, or its program would wait
// for ever. `reason` says what is wrong with it. `on_failure` is told if the
// program still waits: no reader returns it, since that may be another request,
// which would only be answered with it (AfterForgets).
void Refuse(
    const bedrock::FileDescriptor &device, const dcfs::RequestHeader &header,
    const absl::Status &reason,
    const absl::AnyInvocable<void(const absl::Status &) const> &on_failure);

}  // namespace fusewire

#endif  // FUSEWIRE_REFUSAL_H_

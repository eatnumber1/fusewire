// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_INTERRUPTS_TEXT_H_
#define PROOFS_INTERRUPTS_TEXT_H_

#include <span>
#include <string>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// The text of kernel_interrupts.tla for the kernels of `tables` (kernels.h):
// which requests they send an INTERRUPT of, from the `interrupts` rows. A row
// of another form is one of a kernel that may do so for any request. An error
// for a kernel without such a row.
absl::StatusOr<std::string> KernelInterruptsModule(
    std::span<const ReleaseTable> tables);

}  // namespace dcfs

#endif  // PROOFS_INTERRUPTS_TEXT_H_

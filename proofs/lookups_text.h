// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_LOOKUPS_TEXT_H_
#define PROOFS_LOOKUPS_TEXT_H_

#include <span>
#include <string>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// The text of kernel_lookups.tla for the kernels of `tables` (kernels.h): what
// they do with the lookup of an entry that a reply has, and with those of an
// inode that they let go of, from the `lookup` and `forget` rows. An error for
// a kernel without rows of each, and for a row this cannot read.
absl::StatusOr<std::string> KernelLookupsModule(
    std::span<const ReleaseTable> tables);

}  // namespace dcfs

#endif  // PROOFS_LOOKUPS_TEXT_H_

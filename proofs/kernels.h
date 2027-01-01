// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_KERNELS_H_
#define PROOFS_KERNELS_H_

#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// The kernels that a fact is of: those of `table` (kernel/extract/table.txt),
// which are x86-64's, and after them one for each release and architecture of
// `architectures` (architectures.txt), with the rows of x86-64 less those that
// only x86-64 has, and its own. An error for a file with no other architecture,
// and for one that is not of this table.
absl::StatusOr<std::vector<ReleaseTable>> KernelsOf(
    std::string_view table, std::string_view architectures);

}  // namespace dcfs

#endif  // PROOFS_KERNELS_H_

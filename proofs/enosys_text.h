// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_ENOSYS_TEXT_H_
#define PROOFS_ENOSYS_TEXT_H_

#include <span>
#include <string>
#include <string_view>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// The text of after_enosys.h for the kernels of `tables` (kernels.h): the
// requests that each release sends no more once one was answered with ENOSYS,
// from the `enosys` rows. One that another function may start again (`set by`)
// is left out. An error for a release without such rows, and for a row this
// cannot read.
absl::StatusOr<std::string> AfterEnosysHeader(
    std::span<const ReleaseTable> tables);

}  // namespace dcfs

#endif  // PROOFS_ENOSYS_TEXT_H_

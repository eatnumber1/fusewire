// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_ENOSYS_TEXT_H_
#define PROOFS_ENOSYS_TEXT_H_

#include <string>
#include <string_view>

#include "absl/status/statusor.h"

namespace dcfs {

// The text of after_enosys.h for `file` (kernel/extract/table.txt): the
// requests that each release sends no more once one was answered with ENOSYS,
// from the `enosys` rows. One that another function may start again (`set by`)
// is left out. An error for a release without such rows, and for a row this
// cannot read.
absl::StatusOr<std::string> AfterEnosysHeader(std::string_view file);

}  // namespace dcfs

#endif  // PROOFS_ENOSYS_TEXT_H_

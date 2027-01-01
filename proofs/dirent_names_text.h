// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_DIRENT_NAMES_TEXT_H_
#define PROOFS_DIRENT_NAMES_TEXT_H_

#include <string>
#include <string_view>

#include "absl/status/statusor.h"

namespace dcfs {

// The text of dirent_names.h for `file` (kernel/extract/table.txt): the name of
// an entry at which the kernel refuses the answer to a READDIR or a
// READDIRPLUS, from the rows of the functions that parse them. An error for a
// release that has no such name in one of the two, for an error that is of
// something else than the name, and for a row this cannot read.
absl::StatusOr<std::string> DirentNamesHeader(std::string_view file);

}  // namespace dcfs

#endif  // PROOFS_DIRENT_NAMES_TEXT_H_

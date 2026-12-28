// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Many files as one, which is how a kernel's sources go from the action that
// prepares its tree to the one that analyses them (//kernel/rows).
#ifndef KERNEL_EXTRACT_BUNDLE_H_
#define KERNEL_EXTRACT_BUNDLE_H_

#include <string>
#include <string_view>

#include "absl/container/btree_map.h"
#include "absl/status/statusor.h"

namespace dcfs {

// Each file's text by its name.
using Files = absl::btree_map<std::string, std::string>;

// `files` as one text: for each, by name, `NAME SIZE`, a new line and its
// bytes. No name has a space or a new line in it.
std::string Bundled(const Files &files);

// The files of a text that Bundled made.
absl::StatusOr<Files> Unbundled(std::string_view text);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_BUNDLE_H_

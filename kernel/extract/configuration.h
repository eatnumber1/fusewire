// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which configuration of a kernel its rows are of. What the preprocessor leaves
// out of fs/fuse is in no row, and nothing else in the table says that.
#ifndef KERNEL_EXTRACT_CONFIGURATION_H_
#define KERNEL_EXTRACT_CONFIGURATION_H_

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "kernel/extract/bundle.h"

namespace dcfs {

// `KERNEL config NAME | is VALUE`, or `... | is not set`, for each option that
// the sources and headers of fs/fuse in `files` name, whatever they ask of it,
// also those that are not built. The value is that of the header that Kconfig
// made for the build. Of an option that is built as a module the row says what
// each way to ask for it gives. It is an error where that header is missing, or
// where fs/fuse itself is a module, to which IS_REACHABLE gives another answer.
absl::StatusOr<std::vector<std::string>> ConfigurationRows(
    std::string_view kernel, const Files &files);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_CONFIGURATION_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// For a file system that has a value in memory which a program reads as a
// whole.
#ifndef FUSEWIRE_PUT_WHOLE_H_
#define FUSEWIRE_PUT_WHOLE_H_

#include <cstddef>
#include <span>

#include "absl/status/statusor.h"

namespace fusewire {

// Copies `value` into `out` and gives its size, by the rule of getxattr(2) and
// listxattr(2): ERANGE if it does not fit, but only the size if `out` is empty.
absl::StatusOr<size_t> PutWhole(std::span<const char> value,
                                std::span<char> out);

}  // namespace fusewire

#endif  // FUSEWIRE_PUT_WHOLE_H_

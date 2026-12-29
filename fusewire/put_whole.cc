// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/put_whole.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <span>

#include "absl/status/statusor.h"
#include "bedrock/status.h"

namespace fusewire {

absl::StatusOr<size_t> PutWhole(std::span<const char> value,
                                std::span<char> out) {
  if (out.empty()) return value.size();
  if (value.size() > out.size()) {
    return bedrock::ErrnoToStatus(ERANGE, "a value larger than its buffer");
  }
  std::ranges::copy(value, out.begin());
  return value.size();
}

}  // namespace fusewire

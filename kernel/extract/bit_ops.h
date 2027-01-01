// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The kernel's functions of one bit (Documentation/atomic_bitops.txt). The
// headers of each architecture have them under names of their own.
#ifndef KERNEL_EXTRACT_BIT_OPS_H_
#define KERNEL_EXTRACT_BIT_OPS_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace dcfs {

// A function that changes or asks one bit.
struct BitOp {
  std::string bit = {};  // the enumerator's name
  int64_t number = 0;    // its value
  bool asks = false;
  std::optional<bool> to = std::nullopt;  // what it is from then on
  bool atomic = true;  // false for __set_bit, __test_and_set_bit, etc.
};

// What `name` does, whatever the header that it is of puts before and after it;
// nothing when that is not known.
std::optional<BitOp> BitOpOf(std::string_view name);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_BIT_OPS_H_

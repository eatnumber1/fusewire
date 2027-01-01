// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/bit_ops.h"

#include <algorithm>
#include <optional>
#include <string_view>

#include "absl/strings/strip.h"

namespace dcfs {

std::optional<BitOp> BitOpOf(std::string_view name) {
  for (std::string_view before : {"generic_", "const_", "arch_"}) {
    absl::ConsumePrefix(&name, before);
  }
  bool atomic = !name.starts_with("__");
  name.remove_prefix(std::min(name.find_first_not_of('_'), name.size()));
  for (std::string_view after : {"_acquire", "_lock", "_unlock"}) {
    absl::ConsumeSuffix(&name, after);
  }
  if (name == "set_bit") return BitOp{.to = true, .atomic = atomic};
  if (name == "clear_bit") return BitOp{.to = false, .atomic = atomic};
  if (name == "test_bit") return BitOp{.asks = true, .atomic = false};
  if (name == "test_and_set_bit") {
    return BitOp{.asks = true, .to = true, .atomic = atomic};
  }
  if (name == "test_and_clear_bit") {
    return BitOp{.asks = true, .to = false, .atomic = atomic};
  }
  return std::nullopt;
}

}  // namespace dcfs

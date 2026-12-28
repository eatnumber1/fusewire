// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/bit_ops.h"

#include <algorithm>
#include <optional>
#include <string_view>

#include "absl/strings/strip.h"

namespace dcfs {

std::optional<BitOp> BitOpOf(std::string_view name) {
  for (std::string_view before : {"generic", "const", "arch"}) {
    absl::ConsumePrefix(&name, before);
  }
  name.remove_prefix(std::min(name.find_first_not_of('_'), name.size()));
  for (std::string_view after : {"_acquire", "_lock", "_unlock"}) {
    absl::ConsumeSuffix(&name, after);
  }
  if (name == "set_bit") return BitOp{.to = true};
  if (name == "clear_bit") return BitOp{.to = false};
  if (name == "test_bit") return BitOp{.asks = true};
  if (name == "test_and_set_bit") return BitOp{.asks = true, .to = true};
  if (name == "test_and_clear_bit") return BitOp{.asks = true, .to = false};
  return std::nullopt;
}

}  // namespace dcfs

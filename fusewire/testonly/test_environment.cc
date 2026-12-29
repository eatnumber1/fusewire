// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/testonly/test_environment.h"

#include <optional>
#include <string>
#include <string_view>

#include "bedrock/syscalls.h"
#include "gtest/gtest.h"

namespace dcfs {

std::string RequiredVariable(std::string_view name) {
  std::optional<std::string> value = bedrock::syscalls::getenv(name);
  if (!value.has_value()) {
    ADD_FAILURE() << "the variable " << name << " is not set";
    return "";
  }
  return *value;
}

}  // namespace dcfs

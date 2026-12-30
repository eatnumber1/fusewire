// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/testonly/test_arguments.h"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include "absl/base/no_destructor.h"
#include "absl/container/flat_hash_map.h"
#include "absl/strings/strip.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

absl::flat_hash_map<std::string, std::string> &Arguments() {
  static absl::NoDestructor<absl::flat_hash_map<std::string, std::string>>
      arguments;
  return *arguments;
}

}  // namespace

void SetTestArguments(std::span<const std::string_view> args) {
  absl::flat_hash_map<std::string, std::string> &arguments = Arguments();
  for (std::string_view arg : args) {
    if (!absl::ConsumePrefix(&arg, "--")) continue;
    size_t equals = arg.find('=');
    if (equals == std::string_view::npos) continue;
    arguments.insert_or_assign(std::string(arg.substr(0, equals)),
                               std::string(arg.substr(equals + 1)));
  }
}

std::string RequiredArgument(std::string_view name) {
  const absl::flat_hash_map<std::string, std::string> &arguments = Arguments();
  auto found = arguments.find(name);
  if (found == arguments.end()) {
    ADD_FAILURE() << "the argument --" << name << " is not set";
    return "";
  }
  return found->second;
}

}  // namespace dcfs

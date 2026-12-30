// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Arguments of a test's own command line (`--NAME=VALUE`).
#ifndef FUSEWIRE_TESTONLY_TEST_ARGUMENTS_H_
#define FUSEWIRE_TESTONLY_TEST_ARGUMENTS_H_

#include <span>
#include <string>
#include <string_view>

namespace dcfs {

// Records each `--NAME=VALUE` entry in `args` for RequiredArgument.
void SetTestArguments(std::span<const std::string_view> args);

// The value of `--NAME=VALUE` from SetTestArguments: a test failure if it is
// not set (the value is then empty). A check that reads its input from it
// cannot pass without it.
std::string RequiredArgument(std::string_view name);

}  // namespace dcfs

#endif  // FUSEWIRE_TESTONLY_TEST_ARGUMENTS_H_

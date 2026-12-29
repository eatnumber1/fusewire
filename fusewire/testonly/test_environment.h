// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A variable of a test's own environment.
#ifndef FUSEWIRE_TESTONLY_TEST_ENVIRONMENT_H_
#define FUSEWIRE_TESTONLY_TEST_ENVIRONMENT_H_

#include <string>
#include <string_view>

namespace dcfs {

// The value of a variable the test needs: a test failure if it is not set
// (the value is then empty). A check that reads its input from it cannot pass
// without it.
std::string RequiredVariable(std::string_view name);

}  // namespace dcfs

#endif  // FUSEWIRE_TESTONLY_TEST_ENVIRONMENT_H_

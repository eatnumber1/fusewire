// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The loopback file system's program (examples/loopback/mount_request.h has
// its command lines).

#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

#include "absl/log/initialize.h"
#include "bedrock/span_of.h"
#include "examples/loopback/serve.h"

int main(int argc, char *argv[]) {
  absl::InitializeLog();
  std::span<char *> words = bedrock::SpanOf(argv, static_cast<size_t>(argc));
  std::vector<std::string_view> args(words.begin(), words.end());
  return loopback::RunProgram(args, loopback::Transfers::kKernel);
}

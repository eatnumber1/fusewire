// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The loopback file system's program (examples/loopback/mount_request.h has
// its command lines).

#include <span>
#include <string_view>
#include <vector>

#include "bedrock/init.h"
#include "examples/loopback/serve.h"

int main(int argc, char *argv[]) {
  std::span<char *> words = bedrock::Init(argc, argv);
  std::vector<std::string_view> args(words.begin(), words.end());
  return loopback::RunProgram(args, loopback::Transfers::kKernel);
}

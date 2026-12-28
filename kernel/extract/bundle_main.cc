// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Writes the bundle (bundle.h) of a kernel's prepared tree (gather.h) to
// standard output:
//   bundle SOURCE BUILD LOG [WANTED]...
#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/strings/str_format.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "kernel/extract/bundle.h"
#include "kernel/extract/gather.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"

namespace {

// SOURCE, BUILD and LOG.
constexpr size_t kTreeArguments = 3;

absl::Status Run(const std::vector<std::string> &arguments) {
  if (arguments.size() < kTreeArguments) {
    return dcfs::InvalidArgumentErrorBuilder()
           << "usage: bundle SOURCE BUILD LOG [WANTED]...";
  }
  ASSIGN_OR_RETURN(
      dcfs::Files files,
      dcfs::Gathered(
          llvm::vfs::createPhysicalFileSystem(),
          {.source = arguments[0], .build = arguments[1], .log = arguments[2]},
          {arguments.begin() + kTreeArguments, arguments.end()}));
  llvm::outs() << dcfs::Bundled(files);
  llvm::outs().flush();
  if (llvm::outs().has_error()) {
    return dcfs::ErrnoToStatus(llvm::outs().error().value(), "standard output");
  }
  return absl::OkStatus();
}

}  // namespace

int main(int argc, char *absl_nonnull *absl_nonnull argv) {
  std::span<char *> args = dcfs::SpanOf(argv, static_cast<size_t>(argc));
  std::span<char *> rest = args.subspan(1);
  absl::Status status = Run(std::vector<std::string>(rest.begin(), rest.end()));
  if (!status.ok()) {
    absl::FPrintF(stderr, "bundle: %v\n", status);
    return 1;
  }
  return 0;
}

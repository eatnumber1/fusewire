// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/kernel_ring.h"

#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "bedrock/proc_file.h"
#include "bedrock/status.h"

namespace fusewire {

absl::Status RequireKernelRing(std::string_view path) {
  absl::StatusOr<std::string> state = bedrock::ReadProcFile(path);
  if (absl::IsNotFound(state.status())) {
    return bedrock::FailedPreconditionErrorBuilder()
           << "this kernel has no FUSE over io_uring, for there is no " << path
           << ": it needs Linux 6.18 or later with CONFIG_FUSE_IO_URING";
  }
  ABSL_RETURN_IF_ERROR(state.status());
  if (absl::StartsWith(*state, "Y")) return absl::OkStatus();
  return bedrock::FailedPreconditionErrorBuilder()
         << "FUSE over io_uring is off in this kernel: write 1 to " << path
         << ", or boot with fuse.enable_uring=1, to turn it on";
}

}  // namespace fusewire

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_LOOPBACK_SERVE_H_
#define EXAMPLES_LOOPBACK_SERVE_H_

#include <span>
#include <string_view>

#include "absl/status/status.h"
#include "examples/loopback/mount_request.h"

namespace loopback {

// Who reads and writes the source's files for the programs that use the mount.
enum class Transfers {
  // The kernel, by itself, where it can (FUSE passthrough).
  kKernel,
  // This process, for each read and write that the kernel's cache doesn't
  // answer. A benchmark of the server wants it.
  kServer,
};

// Mounts the file system that `request` asks for and serves it until it is
// unmounted or a termination signal comes, which unmounts it. For a request in
// the background it returns in a new process, and the one that called it ends:
// with success once the mount is served, or with failure, and then the new
// process has the reason. Only a process with one thread may call it.
absl::Status Serve(const MountRequest &request, Transfers transfers);

// The whole program, whose command line is `args`. It gives the exit status.
int RunProgram(std::span<const std::string_view> args, Transfers transfers);

}  // namespace loopback

#endif  // EXAMPLES_LOOPBACK_SERVE_H_

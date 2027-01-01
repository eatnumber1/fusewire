// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Serves the file system of docs/tutorial.md: hello MOUNTPOINT.

#include <sys/mount.h>  // IWYU pragma: keep (MS_* macros)

#include <cstdlib>
#include <span>
#include <string>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/strings/str_format.h"
#include "bedrock/fd.h"
#include "bedrock/init.h"
#include "examples/hello/hello.h"
#include "examples/serve_mount.h"
#include "fusewire/file_system_server.h"

namespace {

absl::Status Serve(const std::string &mountpoint) {
  ASSIGN_OR_RETURN(bedrock::FileDescriptor device, examples::OpenFuseDevice());
  ASSIGN_OR_RETURN(bedrock::FileDescriptor stop,
                   examples::BlockTerminationSignals());
  hello::Hello file_system;
  fusewire::FileSystemServer server(file_system, file_system.root());
  return examples::ServeMount({.name = "hello",
                               .type = "fuse.hello",
                               .mountpoint = mountpoint,
                               .flags = MS_RDONLY | MS_NOSUID | MS_NODEV},
                              device, stop, hello::Hello::Init, server);
}

}  // namespace

int main(int argc, char *argv[]) {
  std::span<char *> args = bedrock::Init(argc, argv);
  if (args.size() != 2) {
    absl::FPrintF(stderr, "usage: hello MOUNTPOINT\n");
    return EXIT_FAILURE;
  }
  if (absl::Status served = Serve(args[1]); !served.ok()) {
    absl::FPrintF(stderr, "hello: %v\n", served);
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}

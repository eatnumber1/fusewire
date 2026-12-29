// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/loopback/serve.h"

#include <fcntl.h>
#include <sys/mount.h>  // IWYU pragma: keep (MS_* macros)
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_format.h"
#include "absl/types/optional_ref.h"
#include "bedrock/fd.h"
#include "bedrock/fork_split.h"
#include "bedrock/proc_file.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "examples/loopback/closer.h"
#include "examples/loopback/loopback.h"
#include "examples/loopback/mount_request.h"
#include "examples/loopback/source_handles.h"
#include "examples/loopback/source_nodes.h"
#include "examples/serve_mount.h"
#include "fusewire/file_system_server.h"
#include "fusewire/fuse_wire.h"

namespace loopback {
namespace {

namespace syscalls = ::bedrock::syscalls;
using ::bedrock::FileDescriptor;

constexpr char kType[] = "fuse.loopback";

// Leaves the terminal and the standard streams of whoever started the program:
// they may wait for the streams' end.
absl::Status LeaveCaller() {
  RETURN_IF_ERROR(syscalls::setsid().status());
  ASSIGN_OR_RETURN(FileDescriptor null, syscalls::open("/dev/null", O_RDWR));
  for (int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}) {
    RETURN_IF_ERROR(syscalls::dup2(null, fd));
  }
  return absl::OkStatus();
}

// Goes on in a child, with the socket that it writes to once the mount is
// served. This process waits for that, and ends. The fork comes before every
// thread, because a child has only the one that forked.
absl::StatusOr<FileDescriptor> GoToBackground() {
  ASSIGN_OR_RETURN(auto sockets, syscalls::socketpair(AF_UNIX, SOCK_STREAM, 0));
  auto &[parents, childs] = sockets;
  return bedrock::ForkSplit(
      [&]() -> absl::StatusOr<FileDescriptor> {
        parents = FileDescriptor();
        // Whoever started the program may unmount what it is in. Each thread of
        // the pool keeps the directory that it starts in.
        RETURN_IF_ERROR(syscalls::chdir("/"));
        return std::move(childs);
      },
      [&](auto /*child*/) {
        childs = FileDescriptor();
        char served = 0;
        absl::StatusOr<size_t> got =
            syscalls::read(parents, &served, sizeof(served));
        // The end of the stream is the child's end.
        return got.ok() && *got > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
      });
}

// Lets the process that waits in GoToBackground end. `parent` is the socket to
// it.
absl::Status TellServed(FileDescriptor parent) {
  RETURN_IF_ERROR(LeaveCaller());
  // It may have been killed meanwhile, which is no reason to stop.
  constexpr char kServed = 1;
  bedrock::LogIfFailed(
      syscalls::send(parent, &kServed, sizeof(kServed), MSG_NOSIGNAL),
      "that the mount is served");
  return absl::OkStatus();
}

// Lets this process hold open as many files as the kernel lets anyone
// (fs.nr_open): there is a descriptor for every object that the kernel
// remembers, and those are as many as its memory has room for.
absl::Status RaiseFileLimit() {
  ASSIGN_OR_RETURN(std::string text,
                   bedrock::ReadProcFile("/proc/sys/fs/nr_open"));
  rlim_t files = 0;
  if (!absl::SimpleAtoi(text, &files)) {
    return bedrock::InternalErrorBuilder() << "fs.nr_open is not a number";
  }
  return syscalls::setrlimit(RLIMIT_NOFILE,
                             {.rlim_cur = files, .rlim_max = files});
}

// Serves `source` through `device`, which is not mounted yet. `parent`, if
// there is one, is the socket of GoToBackground.
absl::Status ServeSource(const MountRequest &request,
                         const FileDescriptor &device, FileDescriptor source,
                         std::optional<SourceHandles> handles,
                         std::optional<FileDescriptor> parent,
                         Transfers transfers) {
  RETURN_IF_ERROR(RaiseFileLimit());
  ASSIGN_OR_RETURN(FileDescriptor stop, examples::BlockTerminationSignals());
  ASSIGN_OR_RETURN(absl_nonnull std::unique_ptr<Closer> closer,
                   Closer::Create());
  ASSIGN_OR_RETURN(
      absl_nonnull std::unique_ptr<SourceNodes> nodes,
      SourceNodes::Of(std::move(source), std::move(handles), *closer));
  absl::optional_ref<const FileDescriptor> passthrough =
      transfers == Transfers::kKernel
          ? absl::optional_ref<const FileDescriptor>(device)
          : std::nullopt;
  Loopback file_system(*nodes, *closer, passthrough);
  fusewire::FileSystemServer server(file_system, nodes->root());
  return examples::ServeMount(
      {.name = request.name,
       .type = kType,
       .mountpoint = request.mountpoint,
       .flags = request.flags},
      device, stop,
      [&file_system](const dcfs::InitOffer &offer) {
        return file_system.Init(offer);
      },
      server,
      [&parent] {
        return parent.has_value() ? TellServed(*std::exchange(parent, {}))
                                  : absl::OkStatus();
      });
}

}  // namespace

absl::Status Serve(const MountRequest &request, Transfers transfers) {
  if ((request.flags & MS_REMOUNT) != 0) {
    return syscalls::mount(request.name.c_str(), request.mountpoint, kType,
                           request.flags, /*data=*/"");
  }
  // What can be wrong with the request or the machine comes first, where the
  // caller sees it at once.
  ASSIGN_OR_RETURN(FileDescriptor device, examples::OpenFuseDevice());
  ASSIGN_OR_RETURN(
      FileDescriptor source,
      syscalls::open(request.source, O_PATH | O_DIRECTORY | O_CLOEXEC));
  ASSIGN_OR_RETURN(std::optional<SourceHandles> handles,
                   SourceHandles::Of(request.source));
  std::optional<FileDescriptor> parent;
  if (request.background) {
    ASSIGN_OR_RETURN(parent, GoToBackground());
  }
  return ServeSource(request, device, std::move(source), std::move(handles),
                     std::move(parent), transfers);
}

int RunProgram(std::span<const std::string_view> args, Transfers transfers) {
  absl::StatusOr<MountRequest> request = ParseCommandLine(args);
  absl::Status served =
      request.ok() ? Serve(*request, transfers) : request.status();
  if (served.ok()) return EXIT_SUCCESS;
  absl::FPrintF(stderr, "loopback: %v\n", served);
  return EXIT_FAILURE;
}

}  // namespace loopback

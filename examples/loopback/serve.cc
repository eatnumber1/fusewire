// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/loopback/serve.h"

// include-cleaner attributes sigset_t to this header, and SIG_BLOCK to
// <signal.h>, not <csignal>.
#include <bits/types/sigset_t.h>
#include <fcntl.h>
#include <linux/stat.h>
// NOLINTNEXTLINE(modernize-deprecated-headers): the declarations' header.
#include <signal.h>
#include <sys/mount.h>  // IWYU pragma: keep (MS_* macros)
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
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
#include "fusewire/connection.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_mount.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/kernel_ring.h"
#include "ringwork/pool.h"

namespace loopback {
namespace {

namespace syscalls = ::bedrock::syscalls;
using ::bedrock::FileDescriptor;

// The call of mount(2) that `request` is, with the options `data`.
absl::Status CallMount(const MountRequest &request, const std::string &data) {
  return syscalls::mount(request.name.c_str(), request.mountpoint,
                         "fuse.loopback", request.flags, data.c_str());
}

// The id of the mount at `mountpoint`, which no later mount gets, unlike its
// device number. It sends no request to a file system there, which may be
// served by nobody.
absl::StatusOr<uint64_t> MountAt(const std::string &mountpoint) {
  ASSIGN_OR_RETURN(struct statx root,
                   syscalls::statx(bedrock::DirFd::kCwd, mountpoint,
                                   AT_STATX_DONT_SYNC, STATX_MNT_ID_UNIQUE));
  return root.stx_mnt_id;
}

// Mounts the file system of `device`, and gives the mount's id.
absl::StatusOr<uint64_t> Mount(const MountRequest &request,
                               const FileDescriptor &device) {
  std::array<std::string, 2> options = {"default_permissions", "allow_other"};
  RETURN_IF_ERROR(CallMount(
      request, dcfs::FuseMountData(options, syscalls::FuseDeviceOption(device),
                                   syscalls::getuid(), syscalls::getgid())));
  return MountAt(request.mountpoint);
}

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

// Lets the process that waits in GoToBackground end.
absl::Status TellServed(const FileDescriptor &parent) {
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

// Blocks the termination signals, for the threads that start later too, and
// gives a descriptor that is readable once one has come.
absl::StatusOr<FileDescriptor> BlockTerminationSignals() {
  sigset_t signals = {};
  for (int signal : {SIGHUP, SIGINT, SIGTERM}) {
    absl::StatusOr<syscalls::SignalHandler> handler =
        syscalls::sigaction_handler(signal);
    RETURN_IF_ERROR(handler.status());
    // One that the caller had this program ignore, as nohup(1) does, stays
    // ignored. The kernel keeps a blocked one all the same.
    if (*handler != SIG_IGN) sigaddset(&signals, signal);
  }
  RETURN_IF_ERROR(syscalls::pthread_sigmask(SIG_BLOCK, signals));
  return syscalls::signalfd(signals);
}

// Unmounts the mount `served`, which is served no longer, unless its unmount
// was the end: what is mounted there now is not ours. Whoever has a file open
// in it gets ENOTCONN.
absl::Status Unmount(const MountRequest &request, uint64_t served) {
  ASSIGN_OR_RETURN(uint64_t mounted, MountAt(request.mountpoint));
  if (mounted != served) return absl::OkStatus();
  return syscalls::umount2(request.mountpoint, MNT_DETACH);
}

// Serves `source` through `device`, which is not mounted yet. `parent`, if
// there is one, is the socket of GoToBackground.
absl::Status ServeSource(const MountRequest &request,
                         const FileDescriptor &device, FileDescriptor source,
                         std::optional<SourceHandles> handles,
                         std::optional<FileDescriptor> parent) {
  RETURN_IF_ERROR(RaiseFileLimit());
  ASSIGN_OR_RETURN(FileDescriptor stop, BlockTerminationSignals());
  ASSIGN_OR_RETURN(absl_nonnull std::unique_ptr<Closer> closer,
                   Closer::Create());
  ASSIGN_OR_RETURN(
      absl_nonnull std::unique_ptr<SourceNodes> nodes,
      SourceNodes::Of(std::move(source), std::move(handles), *closer));
  Loopback file_system(*nodes, *closer);
  fusewire::FileSystemServer server(file_system, nodes->root());
  // chosen: more than the CPUs of a small machine, because the calls mostly
  // wait for the source's disk, and few enough to cost nothing when idle.
  constexpr size_t kPoolThreads = 16;
  ASSIGN_OR_RETURN(
      absl_nonnull std::unique_ptr<co::ThreadPool> pool,
      co::ThreadPool::Create({.name = "source", .threads = kPoolThreads}));

  ASSIGN_OR_RETURN(uint64_t served, Mount(request, device));
  absl::Cleanup unmount = [&request, served] {
    bedrock::LogIfFailed(Unmount(request, served), "the unmount");
  };
  ASSIGN_OR_RETURN(
      absl_nonnull std::unique_ptr<fusewire::Connection> connection,
      fusewire::Connection::Start(
          device, request.mountpoint,
          [&file_system](const dcfs::InitOffer &offer) {
            return file_system.Init(offer);
          },
          server, *pool));
  if (parent.has_value()) {
    RETURN_IF_ERROR(TellServed(*parent));
    parent.reset();
  }
  return connection->Serve(stop);
}

}  // namespace

absl::Status Serve(const MountRequest &request) {
  if ((request.flags & MS_REMOUNT) != 0) {
    return CallMount(request, /*data=*/"");
  }
  // What can be wrong with the request or the machine comes first, where the
  // caller sees it at once.
  ASSIGN_OR_RETURN(FileDescriptor device,
                   syscalls::open(dcfs::kFuseDevice, O_RDWR | O_CLOEXEC));
  RETURN_IF_ERROR(fusewire::RequireKernelRing());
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
                     std::move(parent));
}

}  // namespace loopback

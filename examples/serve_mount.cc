// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/serve_mount.h"

// include-cleaner attributes sigset_t to this header, and SIG_BLOCK to
// <signal.h>, not <csignal>.
#include <bits/types/sigset_t.h>
#include <fcntl.h>
#include <linux/stat.h>
// NOLINTNEXTLINE(modernize-deprecated-headers): the declarations' header.
#include <signal.h>
#include <sys/mount.h>  // IWYU pragma: keep (MNT_DETACH)

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/cleanup/cleanup.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "fusewire/connection.h"
#include "fusewire/fuse_mount.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "fusewire/kernel_ring.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"

namespace examples {
namespace {

namespace syscalls = ::bedrock::syscalls;
using ::bedrock::FileDescriptor;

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
absl::StatusOr<uint64_t> MountDevice(const Mount &mount,
                                     const FileDescriptor &device) {
  // The kernel checks the files' modes itself, and lets every user in.
  std::array<std::string, 2> options = {"default_permissions", "allow_other"};
  std::string data =
      dcfs::FuseMountData(options, syscalls::FuseDeviceOption(device),
                          syscalls::getuid(), syscalls::getgid());
  RETURN_IF_ERROR(syscalls::mount(mount.name.c_str(), mount.mountpoint,
                                  mount.type.c_str(), mount.flags,
                                  data.c_str()));
  return MountAt(mount.mountpoint);
}

// Unmounts the mount `served`, which is served no longer, unless its unmount
// was the end: what is mounted there now is not ours. Whoever has a file open
// in it gets ENOTCONN.
absl::Status Unmount(const Mount &mount, uint64_t served) {
  ASSIGN_OR_RETURN(uint64_t mounted, MountAt(mount.mountpoint));
  if (mounted != served) return absl::OkStatus();
  return syscalls::umount2(mount.mountpoint, MNT_DETACH);
}

}  // namespace

absl::StatusOr<FileDescriptor> OpenFuseDevice() {
  // The open loads the fuse module, which has the switch.
  ASSIGN_OR_RETURN(FileDescriptor device,
                   syscalls::open(dcfs::kFuseDevice, O_RDWR | O_CLOEXEC));
  RETURN_IF_ERROR(fusewire::RequireKernelRing());
  return device;
}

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

absl::Status ServeMount(
    const Mount &mount, const FileDescriptor &device,
    const FileDescriptor &stop,
    absl::FunctionRef<absl::StatusOr<dcfs::InitChoice>(const dcfs::InitOffer &)>
        choose,
    fusewire::RequestServer &server,
    absl::FunctionRef<absl::Status()> on_served) {
  ASSIGN_OR_RETURN(absl_nonnull std::unique_ptr<bedrock::BlockingPool> pool,
                   bedrock::BlockingPool::Create("pool"));

  ASSIGN_OR_RETURN(std::vector<fusewire::RingThread> plan,
                   fusewire::RingThreadsHere());
  ASSIGN_OR_RETURN(uint64_t served, MountDevice(mount, device));
  absl::Cleanup unmount = [&mount, served] {
    bedrock::LogIfFailed(Unmount(mount, served), "the unmount");
  };
  ASSIGN_OR_RETURN(
      absl_nonnull std::unique_ptr<fusewire::Connection> connection,
      fusewire::Connection::Start(device, mount.mountpoint, choose, plan,
                                  server, *pool));
  RETURN_IF_ERROR(on_served());
  // Whatever ended it, Unmount looks whether the mount is still there.
  return connection->Serve(stop).status();
}

}  // namespace examples

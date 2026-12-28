// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_SERVE_MOUNT_H_
#define EXAMPLES_SERVE_MOUNT_H_

// What the program of an example does around its file system: the mount, the
// threads and the end.

#include <cstdint>
#include <string>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "fusewire/ring_slot.h"

namespace examples {

// The arguments of mount(2).
struct Mount {
  // What the mount table shows as the source.
  std::string name;
  // "fuse.", and the file system's own name.
  std::string type;
  std::string mountpoint;
  // The mountflags.
  uint64_t flags = 0;
};

// Opens /dev/fuse, for one mount. Fails if the kernel cannot serve it through a
// ring (fusewire::RequireKernelRing).
absl::StatusOr<bedrock::FileDescriptor> OpenFuseDevice();

// Blocks the termination signals, for the threads that start later too, and
// gives a descriptor that is readable once one has come.
absl::StatusOr<bedrock::FileDescriptor> BlockTerminationSignals();

// Mounts `device` as `mount` says, and has `server` answer its requests until
// it is unmounted, or until `stop` is readable, which unmounts it. The kernel's
// first message gets what `choose` returns. `on_served` is called once other
// programs can use the mount; an error of it ends the mount.
absl::Status ServeMount(
    const Mount &mount, const bedrock::FileDescriptor &device,
    const bedrock::FileDescriptor &stop,
    absl::FunctionRef<absl::StatusOr<dcfs::InitChoice>(const dcfs::InitOffer &)>
        choose,
    fusewire::RequestServer &server,
    absl::FunctionRef<absl::Status()> on_served = absl::OkStatus);

}  // namespace examples

#endif  // EXAMPLES_SERVE_MOUNT_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_TESTONLY_REFUSE_WRITES_H_
#define FUSEWIRE_TESTONLY_REFUSE_WRITES_H_

#include <sys/syscall.h>

#include <cstdint>
#include <optional>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "bedrock/testonly/syscalls_extra.h"

namespace fusewire {

// From now on the kernel refuses this thread, and what it starts, the system
// call `number` with `error`.
inline absl::Status RefuseFromNowOn(uint32_t number, int error) {
  // A process without privileges may have a filter once it can gain none, which
  // RefuseSyscall leaves to its caller and this does first. Nobody here calls
  // acct(2).
  RETURN_IF_ERROR(bedrock::NotifyAtSyscall(SYS_acct).status());
  return bedrock::RefuseSyscall(number, std::nullopt, error, /*flags=*/0);
}

// So for writev(2). Every message to the FUSE device is one
// (dcfs::WriteFuseDevice).
inline absl::Status RefuseWrites(int error) {
  return RefuseFromNowOn(SYS_writev, error);
}

// So for io_uring_setup(2), with which a thread gets its ring.
inline absl::Status RefuseRings(int error) {
  return RefuseFromNowOn(SYS_io_uring_setup, error);
}

}  // namespace fusewire

#endif  // FUSEWIRE_TESTONLY_REFUSE_WRITES_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_TESTONLY_REFUSE_WRITES_H_
#define FUSEWIRE_TESTONLY_REFUSE_WRITES_H_

#include <sys/syscall.h>

#include <optional>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "bedrock/testonly/syscalls_extra.h"

namespace fusewire {

// From now on the kernel refuses this thread, and what it starts, writev(2)
// with `error`. Every message to the FUSE device is one
// (dcfs::WriteFuseDevice).
inline absl::Status RefuseWrites(int error) {
  // A process without privileges may have a filter once it can gain none, which
  // RefuseSyscall leaves to its caller and this does first. Nobody here calls
  // acct(2).
  RETURN_IF_ERROR(bedrock::NotifyAtSyscall(SYS_acct).status());
  return bedrock::RefuseSyscall(SYS_writev, std::nullopt, error, /*flags=*/0);
}

}  // namespace fusewire

#endif  // FUSEWIRE_TESTONLY_REFUSE_WRITES_H_

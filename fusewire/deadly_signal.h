// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_DEADLY_SIGNAL_H_
#define FUSEWIRE_DEADLY_SIGNAL_H_

#include <string_view>

#include "absl/status/statusor.h"

namespace dcfs {

// Whether `status`, a thread's /proc/<tid>/status, shows a signal that ends its
// program once the thread's system call returns: SIGKILL, or a pending one that
// is neither blocked, ignored nor caught and ends a program by default. SIGKILL
// alone does not tell: the kernel makes none of a signal that dumps core, nor
// of a second signal to a program of one thread
// (kernel/signal.c:complete_signal, Linux v7.3-rc7). Of a traced thread only
// SIGKILL counts, for its tracer decides about any other. An error if a line is
// missing or malformed.
// Pinned: KernelFactsFuseInterruptTest.WhichSignalsQueueAnInterrupt
// Pinned: KernelFactsFuseInterruptTest.ATracedCallerIsNotMarkedDeadlyByAFatalSignal
absl::StatusOr<bool> ShowsADeadlySignal(std::string_view status);

}  // namespace dcfs

#endif  // FUSEWIRE_DEADLY_SIGNAL_H_

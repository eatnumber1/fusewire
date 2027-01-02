// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether who sends a request and waits goes on only once no server can get it
// any more, so that what it is about may be dropped (references.h). Derived
// from each path of __fuse_request_send (WaitRunner), as is that
// fuse_simple_request sends in no other way.
// Taken for granted: prepare_to_wait_event returns 0 or an error. That nobody
// reads a request that was taken from its list is G7.
#ifndef KERNEL_EXTRACT_WAITED_SENDS_H_
#define KERNEL_EXTRACT_WAITED_SENDS_H_

#include <string>

#include "absl/container/btree_set.h"
#include "kernel/extract/program.h"

namespace dcfs {

// Why that is not so in `fuse`, `FILE:FUNC: WHY`; empty where it is, or where
// no function reads a handle.
absl::btree_set<std::string> NotWaitedFor(const FuseProgram &fuse);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_WAITED_SENDS_H_

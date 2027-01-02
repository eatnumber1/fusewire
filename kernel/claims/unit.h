// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// How a source of a kernel is compiled together with claims about it, for the
// prover (bedrock/equivalence of bedrock). The claims are C, and include the
// source, so they see what is static in it.
#ifndef KERNEL_CLAIMS_UNIT_H_
#define KERNEL_CLAIMS_UNIT_H_

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "kernel/extract/bundle.h"

namespace dcfs {

struct ClaimUnit {
  // What clang reads, each by its path.
  Files files;
  // Of clang, but for where its output goes: those of the kernel's own build of
  // the source, and then what the prover needs.
  std::vector<std::string> arguments;
};

// The unit of `claims` about `source`, such as `fs/fuse/dev.c`, of the kernel
// of `bundle` (bundle.h), with all of its files below the directory `tree`.
// `headers`, each by its name, are beside the claims.
absl::StatusOr<ClaimUnit> ClaimUnitOf(const Files &bundle,
                                      std::string_view source,
                                      std::string_view claims,
                                      const Files &headers,
                                      std::string_view tree);

}  // namespace dcfs

#endif  // KERNEL_CLAIMS_UNIT_H_

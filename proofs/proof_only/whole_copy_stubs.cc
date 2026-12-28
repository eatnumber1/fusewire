// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A copy of any length for crux-llvm, in place of the byte by byte copy of
// bedrock's stubs (5 there), which ends only for a length with a bound: the
// tool's own memcpy, one step whatever the length is. It says what C does: both
// ranges lie in their allocations, and it refuses two that overlap, also for a
// memmove, which is allowed them (a proof is then red, not wrong). A copy of no
// bytes may have null for a place, as an empty vector's is.
#include <cstddef>

#include "absl/base/nullability.h"

namespace dcfs {

// NOLINTBEGIN(misc-use-internal-linkage): the linker resolves these names, as
// the symbols they override (the `__asm__` of each).

// (A null place is one of the errors that the tool finds in it.)
void *absl_nullable ToolsCopy(void *absl_nullable to,
                              const void *absl_nullable from,
                              size_t size) __asm__("memcpy");

void WholeMove(void *absl_nullable to, const void *absl_nullable from,
               size_t size) __asm__("proof_memmove_n");
void WholeCopy(void *absl_nullable to, const void *absl_nullable from,
               size_t size) __asm__("proof_memcpy_n");

// no_builtin: else clang makes of the call the instruction that is rewritten
// into a call of this function.
[[clang::no_builtin("memcpy")]] void WholeMove(void *absl_nullable to,
                                               const void *absl_nullable from,
                                               size_t size) {
  if (size != 0) ToolsCopy(to, from, size);
}
[[clang::no_builtin("memcpy")]] void WholeCopy(void *absl_nullable to,
                                               const void *absl_nullable from,
                                               size_t size) {
  if (size != 0) ToolsCopy(to, from, size);
}

// NOLINTEND(misc-use-internal-linkage)

}  // namespace dcfs

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether a direct read or write is asynchronous is asked twice, before its
// arguments are sent and after. end_runner.h takes both answers for the same
// where the field is steady: once others have the struct, nobody sets it.
#ifndef KERNEL_EXTRACT_END_STEADY_H_
#define KERNEL_EXTRACT_END_STEADY_H_

#include <string_view>

#include "clang/AST/Type.h"
#include "kernel/extract/program.h"

namespace dcfs {

inline constexpr std::string_view kSteadyField = "fuse_io_priv.async";

// Whether `type` is the struct of kSteadyField, or points to one. A null type,
// as of the text of an assertion, does not.
bool LeadsToSteady(clang::QualType type);

// Whether fs/fuse uses kSteadyField by its name alone, to load it or to store
// in it, and neither copies its struct nor gives the bytes of one to what may
// change them. Whose the struct is that it stores in, a path shows.
bool IsSteadyByItsUses(const FuseProgram &prog);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_STEADY_H_

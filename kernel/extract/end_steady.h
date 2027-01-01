// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether a direct read or write is asynchronous is asked twice, before its
// arguments are sent and after. end_runner.h takes both answers for the same
// where the field is steady: once others have the struct, nobody sets it.
#ifndef KERNEL_EXTRACT_END_STEADY_H_
#define KERNEL_EXTRACT_END_STEADY_H_

#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Type.h"
#include "kernel/extract/kernel_functions.h"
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

// Whether `e` is the address of a part of the struct of kSteadyField, or of a
// part of that; also as a function that only reads returns it.
bool IsOfPart(const clang::Expr *absl_nonnull e, const FuseProgram &prog);

// Each function of fs/fuse that gives the address of a part of the struct of
// kSteadyField to what is not shown to change that part alone, and the words
// for it: a function outside fs/fuse is, by its body or a row, or is one of
// `keeps_to_part`.
absl::btree_set<std::pair<std::string, std::string>> PartsGivenAway(
    const FuseProgram &prog, std::span<const KernelFunction> keeps_to_part);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_STEADY_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether an object that is sent when a count of references ends was always
// filled by then: RELEASE's, which fuse_file_put sends. No store says so. It is
// so when
//   each reference that is dropped before the object is filled was taken for
//   that drop, by who drops it or for the memory that holds it; and
//   the one the object was made with is dropped only once it is filled, and
//   nobody changes the object who does not have that one.
// Then the count cannot end while the first is held, and the object is filled
// when it is dropped. Each path through each function that has to do with the
// count is run on abstract values, with the functions it calls where what they
// do with a reference is not a matter of their own, those outside fs/fuse that
// call it back included.
//
// Taken for granted, of every kernel and no function of fs/fuse:
//   memory is freed once and not used after. A reference that memory holds is
//   dropped by who then frees that memory, so it is dropped once. It is this
//   that says that a request's `end` runs at most once, and never when to send
//   it failed.
//   the VFS calls `release` once for a file whose `open` returned 0, or whose
//   finish_open did, and for no other. An O_DIRECT open of a file with no
//   direct_IO fails after that and is released still, so a file with none is
//   refused.
//   kzalloc gives zeroed memory, and refcount_t's functions do as they say.
//   a pointer to a member that container_of is given by a list, or by who calls,
//   is of an object of the type that container_of names.
// syntax_gate.h asks of fs/fuse's code that the address of one field is not used
// to get at another, and that neither the object nor a file is copied by its
// bytes through a void *, which private_data is. It does not yet ask that, and
// it is taken for granted, of
//   a field in a struct or an array in the object;
//   an address of a field that is stored in a void *, but by a declaration;
//   what a global is initialised with, for the void * that an object is kept in;
//   functions outside fs/fuse that are given a void * with the object behind it.
#ifndef KERNEL_EXTRACT_REFERENCES_H_
#define KERNEL_EXTRACT_REFERENCES_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"

namespace dcfs {

// The kernels' own take some 1'100'000.
inline constexpr int kMaxSteps = 4'000'000;

struct References {
  // The fields that hold a reference of the memory they are in,
  // `STRUCT.FIELD`, sorted.
  std::vector<std::string> held_in = {};
  // Why it is not shown, `FILE:FUNC: WHY`, sorted; empty when it is.
  std::vector<std::string> refused = {};
};

// Follows the references that `count`, a field of a struct with a pointer to
// the object, counts, in `units`, those of fs/fuse, and through the functions
// of `callers`, other units of the kernel that call them back. `root` is the
// prefix stripped from file names. A function that takes more than `max_steps`
// with those that it calls is refused.
References FollowReferences(const clang::FieldDecl *absl_nonnull count,
                            std::span<clang::ASTContext *const> units,
                            std::span<clang::ASTContext *const> callers,
                            std::string_view root, int max_steps = kMaxSteps);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_REFERENCES_H_

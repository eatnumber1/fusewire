// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether a count of references always comes to its end, and the object that is
// sent then was filled: RELEASE's, which fuse_file_put sends. No store says so.
// It was when
//   each reference that is dropped before the object is filled was taken for
//   that drop, by who drops it or for the memory that holds it; and
//   the one the object was made with is dropped only once it is filled, and
//   nobody changes the object who does not have that one.
// Then the count cannot end while the first is held, and the object is filled
// when it is dropped. It does end when
//   no path ends with a reference that it took, or that the object was made
//   with, which it neither dropped, nor left in memory that others have, nor
//   in a file that is opened; and
//   memory with a reference is followed into each function that is given it,
//   but for the one that sends a request. What ends that has the memory then,
//   and who sent it has where it could not be sent. Each of them, and who takes
//   memory that may have one from a list, must drop it or give it on. Not
//   derived yet (G22): that of who takes it from there in another way than by
//   list_del or list_del_init; that anybody takes it at all; that a request
//   that could be sent ends at last; and that a function that is not followed,
//   as it is given the memory while no reference is in it, does not change what
//   ends the request; and
//   memory that holds one is freed only once that one is dropped.
// And no request has the handle of an object once its count ended, when
//   each load of the handle is of an object that somebody keeps: this path, who
//   calls, a file of the VFS, or memory with a reference; and
//   no path then drops what keeps it before the last request that may have the
//   handle is sent. Who waits for that does so to its end (waited_sends.h); and
//   the memory of a request that nobody waits for has a reference of its own.
// A handle is taken to be in each request that is sent while this path leads to
// memory that it was stored in; but not in one that nobody waits for, where
// that is other memory with such a reference, or a variable whose address went
// to no memory. A handle that is used in another way than to store it in a
// field is refused, as is a copy of a struct with one. Who is not known to wait
// for the request that it is given is taken for one that does not. A path that
// comes to a call of what Clang knows not to return has no end. Each path
// through each function that has to do with the count is run on abstract
// values, with the functions it calls where what they do with a reference is
// not a matter of their own, those outside fs/fuse that call it back included.
//
// Taken for granted, of every kernel and no function of fs/fuse:
//   memory is freed once and not used after. A reference that memory holds is
//   dropped by who then frees that memory, so it is dropped once. That a
//   request's `end` runs at most once, and never when to send it failed, is
//   derived (end_once.h).
//   the VFS calls `release` once for a file whose `open` returned 0, or whose
//   finish_open did, and for no other. Which those are is derived for the
//   latter (opened_files.h), but that an O_DIRECT open of a file with no
//   direct_IO fails after that and is released still, so a file with none is
//   refused.
//   each caller of inode_operations.atomic_open and .tmpfile gives it a file
//   without FMODE_OPENED: one fresh from alloc_empty_file or a variant, whose
//   f_mode is OPEN_FMODE(flags). fs/namei.c has them all: path_openat by
//   lookup_open and do_tmpfile, vfs_lookup_open, dentry_create, and by
//   vfs_tmpfile kernel_tmpfile_open and fs/backing-file.c.
//   the VFS keeps a file, and its private_data, while it calls fs/fuse for it,
//   and the file of a kiocb until ki_complete: a request of direct I/O that
//   nobody waits for has no other reference to what it has the handle of (G8).
//   kzalloc gives zeroed memory, and refcount_t's functions do as they say.
//   a file whose private_data is read as a fuse_dev is one of /dev/fuse, for
//   whose operations fs/fuse asks first.
//   an array is not indexed beyond its end.
//   a pointer to a member that container_of is given by a list, or by who calls,
//   is of an object of the type that container_of names.
// fs/fuse gets at no field by the address of another, and copies neither the
// object nor a file by its bytes. syntax_gate.h asks that of its code: what is
// derived from the object, from an address in it or from private_data is
// refused in each use that the gate does not know. It cannot see, so this is
// taken for granted too:
//   a function outside fs/fuse that is given the object, a file or an address
//   in one is one of kernel_functions.cc, by its name, its header and its type,
//   and does what its row there says, which somebody read: it gets at no other
//   part of the object from the address of one, and copies no bytes over it;
//   a list, a tree or a wait queue keeps the address of a part that list_add,
//   rb_link_node or the like is given, and what is read back from it is not
//   followed: through that another part may be reached, and is not refused;
//   the size beside the address of a part in a fuse_arg or fuse_in_arg is asked
//   of the function that stores the address alone: where another one makes it
//   larger, more than the part is copied, and that is not refused;
//   the functions that TRACE_EVENT writes are called as the types they have;
//   nobody outside fs/fuse and fs/iomap stores in a void * that fs/fuse keeps
//   the object in; fs/iomap only gives back what it is given in one, which
//   outside_slots.h asks of it: a function that it calls through a pointer is
//   taken for one of fs/fuse or one that fs/iomap names, and one to which it
//   gives the address of a struct that is beside a void * reaches no other;
//   the union of a struct fs_parameter is read as what its `type` says;
//   the number of an fl_owner_t is made a pointer in no other function;
//   a struct that has a pointer to a file, or an address in the object, is not
//   copied by its bytes and then read as something else.
#ifndef KERNEL_EXTRACT_REFERENCES_H_
#define KERNEL_EXTRACT_REFERENCES_H_

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "kernel/extract/kernel_functions.h"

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
// with those that it calls is refused. `known` is as FuseProgram's (program.h).
References FollowReferences(const clang::FieldDecl *absl_nonnull count,
                            std::span<clang::ASTContext *const> units,
                            std::span<clang::ASTContext *const> callers,
                            std::string_view root, int max_steps = kMaxSteps,
                            std::optional<std::span<const KernelFunction>>
                                known = KernelFunctions());

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_REFERENCES_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a path knows of a number beside whether it is 0 (end_state.h): its sign,
// as the signed number of its bits. What fs/fuse sends is as long as what it
// took off the iterator of a read or a write, and that is never negative.
//
// Taken for granted, of the interface of those outside fs/fuse, in 32 bits and
// in 64:
//   the iterator that a file's read_iter or write_iter, or direct_IO, is given
//   has no more bytes than the ssize_t that it returns can say. Who calls one
//   sees to that: rw_verify_area refuses more, and import_iovec, import_ubuf,
//   __kernel_read, __kernel_write, splice and io_uring give MAX_RW_COUNT at
//   most, which is below 2 GiB; a driver gives what one request of a disk has;
//   what kTakes names takes the bytes that it returns off the iterator, and
//   iov_iter_single_seg_count returns no more than are left;
//   only a function that is given an iterator puts bytes back in it.
#ifndef KERNEL_EXTRACT_END_NUMBERS_H_
#define KERNEL_EXTRACT_END_NUMBERS_H_

#include <optional>
#include <string_view>

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Type.h"
#include "kernel/extract/end_state.h"
#include "kernel/extract/kernel_functions.h"

namespace dcfs {

// The field of a cell that has its value.
inline constexpr std::string_view kValueOfCell = "*";

// Whether `type` is an unsigned number as wide as a pointer.
bool IsSizeType(clang::QualType type, const clang::ASTContext &context);

// Whether `value` is not negative, also as the signed number of its bits.
bool IsNatural(const EndValue &value);

// `value` without what it says of an iterator.
EndValue Plain(const EndValue &value);

// `value`, of the type `from`, as one of the type `to`.
EndValue AsNumber(const EndValue &value, clang::QualType from,
                  clang::QualType to, const clang::ASTContext &context);

// What `left OP right` comes to, for a `<`, `<=`, `>` or `>=`.
std::optional<bool> Ordered(clang::BinaryOperatorKind op, const EndValue &left,
                            const EndValue &right);

// The value of the cell `object`.
EndValue LoadCell(int object, const EndState &state);
void StoreCell(int object, const EndValue &value, EndState &state);

// A function outside fs/fuse that returns an error, or how many bytes it took
// off the iterator that is its first argument.
inline constexpr KernelFunction kTakes = {
    .name = "iov_iter_extract_pages",
    .header = "include/linux/uio.h",
    .type = "ssize_t (struct iov_iter *, struct page ***, size_t, unsigned int, "
            "iov_iter_extraction_t, size_t *)",
    .does = Handling::kReads,
    .clause = "takes what it returns off the iterator"};
// One that returns how many of the bytes that are left are in one piece.
inline constexpr KernelFunction kCountsPiece = {
    .name = "iov_iter_single_seg_count",
    .header = "include/linux/uio.h",
    .type = "size_t (const struct iov_iter *)",
    .does = Handling::kReads,
    .clause = "counts the bytes of a piece"};

// What a local that is `sum` is once `taken` is added to it.
EndValue Added(const EndValue &sum, const EndValue &taken);
// Drops what `state` says was taken, as it was added to a sum.
void ForgetTaken(EndState &state);
// Drops what `state` says of iterators, as one may have been given bytes back.
void ForgetIterators(EndState &state);
// The same of the one that `variable` points to, which changes.
void ForgetVariable(const clang::VarDecl &variable, EndState &state);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_NUMBERS_H_

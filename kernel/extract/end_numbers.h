// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a path knows of a number beside whether it is 0 (end_state.h): its sign,
// and how it compares with one unsigned local whose address was given away, its
// cell. That is enough to see that a sum of what was read never exceeds what
// was asked for.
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

namespace dcfs {

// The field of a cell that has its value.
inline constexpr std::string_view kValueOfCell = "*";

// Whether `type` is an unsigned number as wide as a pointer.
bool IsSizeType(clang::QualType type, const clang::ASTContext &context);

// Whether `value` is not negative, also as the signed number of its bits.
bool IsNatural(const EndValue &value);

// `value` without what it says of a cell.
EndValue Plain(const EndValue &value);

// `value`, of the type `from`, as one of the type `to`.
EndValue AsNumber(const EndValue &value, clang::QualType from,
                  clang::QualType to, const clang::ASTContext &context);

// What `left OP right` comes to, for a `<`, `<=`, `>` or `>=`.
std::optional<bool> Ordered(clang::BinaryOperatorKind op, const EndValue &left,
                            const EndValue &right);

// The value of the cell `object`, as what is loaded from it now.
EndValue LoadCell(int object, const EndState &state);
void StoreCell(int object, const EndValue &value, EndState &state);
// Drops what `state` says of other numbers by the cell, which changes.
void ForgetCell(int object, EndState &state);
// The same of the variable `variable`.
void ForgetVariable(const clang::VarDecl &variable, EndState &state);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_NUMBERS_H_

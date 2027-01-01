// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/end_numbers.h"

#include <cstddef>
#include <optional>
#include <string>

#include "absl/functional/function_ref.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Type.h"
#include "kernel/extract/end_state.h"

namespace dcfs {
namespace {

using Kind = EndValue::Kind;

// Makes each value of a variable or an operand that is of `which` Plain.
void Forget(absl::FunctionRef<bool(const EndValue &)> which, EndState &state) {
  for (auto &[variable, value] : state.variables) {
    if (which(value)) {
      value = Plain(value);
    }
  }
  for (auto &[operand, value] : state.operands) {
    if (which(value)) {
      value = Plain(value);
    }
  }
}

}  // namespace

bool IsSizeType(clang::QualType type, const clang::ASTContext &context) {
  return type->isUnsignedIntegerType() && !type.isVolatileQualified() &&
         context.getTypeSize(type) == context.getTypeSize(context.VoidPtrTy);
}

bool IsNatural(const EndValue &value) {
  return value.Is(Kind::kZero) || value.Is(Kind::kNatural) ||
         value.Is(Kind::kOfCell) || value.Is(Kind::kWithinCell) ||
         value.Is(Kind::kPartOfRest);
}

EndValue Plain(const EndValue &value) {
  if (value.Is(Kind::kRestOfCell)) {
    return {};
  }
  return IsNatural(value) && !value.Is(Kind::kZero)
             ? EndValue{.kind = Kind::kNatural}
             : value;
}

EndValue AsNumber(const EndValue &value, clang::QualType from,
                  clang::QualType to, const clang::ASTContext &context) {
  auto from_size = context.getTypeSize(from);
  auto to_size = context.getTypeSize(to);
  if (value.Is(Kind::kZero) || value.Is(Kind::kNonZero)) {
    return value;
  }
  if (to_size < from_size) {
    return {};
  }
  if (value.Is(Kind::kNegative)) {
    return to->isSignedIntegerType() ? value
                                     : EndValue{.kind = Kind::kNonZero};
  }
  if (to_size == from_size) {
    return value;
  }
  return value.Is(Kind::kUnknown) && from->isUnsignedIntegerType()
             ? EndValue{.kind = Kind::kNatural}
             : Plain(value);
}

std::optional<bool> Ordered(clang::BinaryOperatorKind op, const EndValue &left,
                            const EndValue &right) {
  if (!right.Is(Kind::kZero)) {
    return std::nullopt;
  }
  bool is_less = left.Is(Kind::kNegative);
  if (op == clang::BO_LT && (is_less || IsNatural(left))) {
    return is_less;
  }
  if (op == clang::BO_GE && (is_less || IsNatural(left))) {
    return !is_less;
  }
  return std::nullopt;
}

EndValue LoadCell(int object, const EndState &state) {
  const EndObject &cell = state.heap[static_cast<size_t>(object)];
  auto value = cell.fields.find(kValueOfCell);
  if (cell.others || value == cell.fields.end()) {
    return {};
  }
  return value->second.Is(Kind::kNatural)
             ? EndValue{.kind = Kind::kOfCell, .object = object}
             : value->second;
}

void StoreCell(int object, const EndValue &value, EndState &state) {
  EndValue plain = Plain(value);
  ForgetCell(object, state);
  state.heap[static_cast<size_t>(object)].fields[std::string(kValueOfCell)] =
      plain;
}

void ForgetCell(int object, EndState &state) {
  Forget(
      [&](const EndValue &value) {
        return !value.Is(Kind::kObject) && !value.Is(Kind::kEnd) &&
               value.object == object;
      },
      state);
}

void ForgetVariable(const clang::VarDecl &variable, EndState &state) {
  Forget(
      [&](const EndValue &value) {
        return (value.Is(Kind::kRestOfCell) || value.Is(Kind::kPartOfRest)) &&
               value.decl == &variable;
      },
      state);
}

}  // namespace dcfs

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
  return type->isUnsignedIntegerType() &&
         context.getTypeSize(type) == context.getTypeSize(context.VoidPtrTy);
}

bool IsNatural(const EndValue &value) {
  return value.Is(Kind::kZero) || value.Is(Kind::kNatural) ||
         value.Is(Kind::kTaken) || value.Is(Kind::kSum);
}

EndValue Plain(const EndValue &value) {
  return value.Is(Kind::kTaken) || value.Is(Kind::kSum)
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
  return from->isUnsignedIntegerType() ? EndValue{.kind = Kind::kNatural}
                                       : Plain(value);
}

std::optional<bool> Ordered(clang::BinaryOperatorKind op, const EndValue &left,
                            const EndValue &right) {
  bool is_less = left.Is(Kind::kNegative);
  if (!right.Is(Kind::kZero) || (!is_less && !IsNatural(left)) ||
      (op != clang::BO_LT && op != clang::BO_GE)) {
    return std::nullopt;
  }
  return is_less == (op == clang::BO_LT);
}

EndValue LoadCell(int object, const EndState &state) {
  const EndObject &cell = state.heap[static_cast<size_t>(object)];
  return cell.others ? EndValue{} : cell.fields.at(kValueOfCell);
}

void StoreCell(int object, const EndValue &value, EndState &state) {
  state.heap[static_cast<size_t>(object)].fields[std::string(kValueOfCell)] =
      Plain(value);
}

EndValue Added(const EndValue &sum, const EndValue &taken) {
  bool is_sum = sum.Is(Kind::kZero) ||
                (sum.Is(Kind::kSum) && sum.decl == taken.decl);
  return is_sum && taken.Is(Kind::kTaken)
             ? EndValue{.kind = Kind::kSum, .decl = taken.decl}
             : EndValue{};
}

void ForgetTaken(EndState &state) {
  Forget([](const EndValue &value) { return value.Is(Kind::kTaken); }, state);
}

void ForgetIterators(EndState &state) {
  Forget([](const EndValue &) { return true; }, state);
}

void ForgetVariable(const clang::VarDecl &variable, EndState &state) {
  Forget([&](const EndValue &value) { return value.decl == &variable; }, state);
}

}  // namespace dcfs

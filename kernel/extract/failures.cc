// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/failures.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/btree_set.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"
#include "kernel/extract/refusals.h"
#include "kernel/extract/written.h"

namespace dcfs {
namespace {

using clang::ASTContext;

// Writes each -1 of what `some` path returns as the source does.
template <typename Returned>
void NameOnes(Returned &some) {
  some.returns.erase(-1);
  some.gives.insert(some.ones.begin(), some.ones.end());
}

// Whether no code of its unit has `f`, an inline function of a header.
bool IsForNobody(const clang::FunctionDecl &f) {
  return f.isInlineSpecified() && !f.isExternallyVisible() && !f.isReferenced();
}

// Adds the rows of `f`, whose Paths are `paths` and whose rows begin with
// `head`, and the names in them.
void AddRows(std::string_view head, const FuseFunction &f, const Paths &paths,
             absl::btree_set<std::string> &rows, Values &values) {
  const ASTContext &context = f.decl->getASTContext();
  Errors errors = ErrorSidesOf(f, paths);
  if (!errors.may) {
    return;
  }
  for (GivenUp &side : errors.sides) {
    NameOnes(side);
    rows.insert(absl::StrCat(head, SideText(side, context, paths.errors())));
    if (side.asks != nullptr) {
      AddValues(*side.asks, context, values);
    }
    if (side.of != nullptr) {
      AddValues(*side.of->getLHS(), context, values);
    }
  }
  Refusals rest = RefusalsBut(f, paths, errors.but);
  NameOnes(rest);
  std::string others = ElseText(rest, paths.errors());
  rows.insert(absl::StrCat(head, others.empty() ? " | else none" : others));
}

}  // namespace

std::vector<std::string> FailureRows(std::string_view kernel,
                                     std::span<ASTContext *const> units,
                                     std::string_view root) {
  FuseProgram program(units, root);
  ErrorNames errors(units);
  AllPaths paths(program, errors);
  absl::btree_set<std::string> rows;
  Values values;
  for (const auto &f : program.functions()) {
    clang::QualType type = f->decl->getReturnType();
    if (!IsForNobody(*f->decl) &&
        (type->isPointerType() || type->isSignedIntegerOrEnumerationType())) {
      AddRows(absl::StrCat(kernel, " ", f->where, " fails"), *f, paths.Of(*f),
              rows, values);
    }
  }
  errors.AddNamed(rows, values);
  for (const auto &[name, value] : values) {
    rows.insert(absl::StrCat(kernel, " value ", name, " | ", value));
  }
  return {rows.begin(), rows.end()};
}

}  // namespace dcfs

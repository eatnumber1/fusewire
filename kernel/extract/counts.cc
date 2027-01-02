// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/counts.h"

#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/counted_code.h"
#include "kernel/extract/program.h"
#include "kernel/extract/references.h"
#include "kernel/extract/table.h"
#include "kernel/extract/waited_sends.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

// The field whose end `f` waits for: COUNT, where all of its body is
// `if (refcount_dec_and_test(&X->COUNT)) ...`; null when it is not.
const clang::FieldDecl *absl_nullable CountOf(const FuseFunction &f) {
  const auto *body = llvm::cast<clang::CompoundStmt>(f.decl->getBody());
  const auto *only = body->size() == 1
                         ? llvm::dyn_cast<clang::IfStmt>(body->body_front())
                         : nullptr;
  if (only == nullptr || only->getElse() != nullptr) {
    return nullptr;
  }
  const clang::Expr *test = only->getCond()->IgnoreParenImpCasts();
  const clang::FunctionDecl *callee = CalleeOf(test);
  if (callee == nullptr || NameOf(callee) != "refcount_dec_and_test") {
    return nullptr;
  }
  const auto *address = llvm::dyn_cast<clang::UnaryOperator>(
      llvm::cast<clang::CallExpr>(test)->getArg(0)->IgnoreParenImpCasts());
  const auto *count = address == nullptr
                          ? nullptr
                          : llvm::dyn_cast<clang::MemberExpr>(
                                address->getSubExpr()->IgnoreParenImpCasts());
  return count == nullptr ? nullptr : FieldOf(count);
}

// The rows of what `f` sends unfilled.
std::vector<std::string *> UnfilledRows(std::string_view kernel,
                                        const FuseFunction &f,
                                        std::vector<std::string> &rows) {
  std::string site = absl::StrCat(kernel, " ", f.where, "#");
  std::vector<std::string *> found;
  for (std::string &row : rows) {
    if (absl::StartsWith(row, site) && absl::StrContains(row, kUnfilledRow)) {
      found.push_back(&row);
    }
  }
  return found;
}

}  // namespace

std::vector<std::string> Counted(std::string_view kernel,
                                 std::span<clang::ASTContext *const> units,
                                 std::span<clang::ASTContext *const> callers,
                                 std::string_view root,
                                 std::vector<std::string> rows) {
  FuseProgram program(units, root);
  std::vector<std::string> more;
  for (const auto &f : program.functions()) {
    std::vector<std::string *> unfilled = UnfilledRows(kernel, *f, rows);
    if (unfilled.empty()) {
      continue;
    }
    const clang::FieldDecl *count = CountOf(*f);
    if (count == nullptr) {
      continue;
    }
    References shown = FollowReferences(count, units, callers, root);
    // That no request has the handle of such an object after that rests on it.
    absl::c_copy(NotWaitedFor(program), std::back_inserter(shown.refused));
    std::string name =
        absl::StrCat(OwnerOf(count), ".", count->getName().str());
    if (!shown.refused.empty()) {
      more.push_back(
          absl::StrCat(kernel, " ", f->where, " not derived: the references ",
                       name, " counts: ", absl::StrJoin(shown.refused, "; ")));
      continue;
    }
    for (std::string *row : unfilled) {
      absl::StrAppend(row, kUnsent, NameOf(f->decl));
    }
    more.push_back(absl::StrCat(
        kernel, " counted ", f->where, " | count=", name, " | held in=",
        shown.held_in.empty() ? "-" : absl::StrJoin(shown.held_in, " ")));
  }
  rows.insert(rows.end(), more.begin(), more.end());
  return rows;
}

std::vector<std::string> SendsNotShown(std::string_view kernel,
                                       std::span<const std::string> rows) {
  std::string end = absl::StrCat(kernel, " end ");
  std::string never = absl::StrCat(":", kSendsInBackground,
                                   " | at most once; never when it fails");
  if (absl::c_any_of(rows, [&](std::string_view row) {
        return absl::StartsWith(row, end) && absl::EndsWith(row, never);
      })) {
    return {};
  }
  std::string counted = absl::StrCat(kernel, " counted ");
  std::vector<std::string> found;
  for (std::string_view row : rows) {
    if (absl::ConsumePrefix(&row, counted)) {
      found.push_back(absl::StrCat(
          kernel, " ", row.substr(0, row.find(' ')),
          " not derived: the references it counts: that ", kSendsInBackground,
          " never runs `end` where it fails is not derived"));
    }
  }
  return found;
}

}  // namespace dcfs

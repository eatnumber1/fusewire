// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/counts.h"

#include <cstddef>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "bedrock/status.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/program.h"
#include "kernel/extract/read_functions.h"
#include "kernel/extract/table.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using Names = absl::btree_set<std::string>;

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

// Whether `s` names the field `count`, of whatever unit.
bool NamesField(const clang::Stmt *absl_nonnull s,
                const clang::FieldDecl *absl_nonnull count) {
  const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
  return member != nullptr && FieldOf(member)->getName() == count->getName() &&
         OwnerOf(FieldOf(member)) == OwnerOf(count);
}

// Whether `s` names one of `functions`, to call it or for its address.
bool NamesOneOf(const clang::Stmt *absl_nonnull s, const FuseProgram &program,
                const Names &functions) {
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
  const FuseFunction *named =
      ref == nullptr
          ? nullptr
          : program.Ours(llvm::dyn_cast<clang::FunctionDecl>(ref->getDecl()));
  return named != nullptr && functions.contains(named->where);
}

// The functions of fs/fuse a statement of which is `so`.
template <typename Predicate>
Names FunctionsWith(const FuseProgram &program, Predicate so) {
  Names names;
  for (const auto &f : program.functions()) {
    if (absl::c_any_of(f->stmts, so)) {
      names.insert(f->where);
    }
  }
  return names;
}

// The variables at file scope that hold one of `functions`, but for those whose
// section the linker discards (EXPORT_SYMBOL's).
Names HoldersOf(const FuseProgram &program, const Names &functions) {
  Names holders;
  for (const clang::VarDecl *absl_nonnull var : program.variables()) {
    const auto *section = var->getAttr<clang::SectionAttr>();
    if (section != nullptr && section->getName() == ".discard.addressable") {
      continue;
    }
    Statements statements;
    statements.TraverseDecl(var);
    if (absl::c_any_of(statements.all, [&](const clang::Stmt *absl_nonnull s) {
          return NamesOneOf(s, program, functions);
        })) {
      holders.insert(
          absl::StrCat(program.FileOf(var), ":", var->getName().str()));
    }
  }
  return holders;
}

// The functions that name `count`, those that name one of them, and so on, with
// the variables that hold one: whoever leads to a change of the count. Who
// names one of `settled` is not asked for.
Names LeadersTo(const clang::FieldDecl *absl_nonnull count,
                const FuseProgram &program, const Names &settled) {
  Names leaders = FunctionsWith(
      program,
      [&](const clang::Stmt *absl_nonnull s) { return NamesField(s, count); });
  Names followed;
  for (size_t before = 0; leaders.size() > before;) {
    before = leaders.size();
    followed.clear();
    absl::c_set_difference(leaders, settled,
                           std::inserter(followed, followed.end()));
    leaders.merge(
        FunctionsWith(program, [&](const clang::Stmt *absl_nonnull s) {
          return NamesOneOf(s, program, followed);
        }));
  }
  leaders.merge(HoldersOf(program, followed));
  return leaders;
}

// Fails unless `sources` have everything that leads to a change of the count
// that `f` waits for.
absl::Status CheckRead(const FuseFunction &f, const FuseProgram &program,
                       const std::vector<std::string> &sources) {
  const clang::FieldDecl *count = CountOf(f);
  if (count == nullptr) {
    return FailedPreconditionErrorBuilder()
           << f.where
           << " is not `if (refcount_dec_and_test(&X->COUNT))` alone";
  }
  Names read;
  Names settled;
  for (std::string_view one : sources) {
    Source source = ParseSource(one);
    (source.settled ? settled : read).insert(source.where);
  }
  Names unread;
  for (const std::string &leader : LeadersTo(count, program, settled)) {
    if (!read.contains(leader) && !settled.contains(leader)) {
      unread.insert(leader);
    }
  }
  if (!unread.empty()) {
    return FailedPreconditionErrorBuilder()
           << "nobody has read what these do with the count that " << f.where
           << " waits for; read them, and add them to its `read` line: "
           << absl::StrJoin(unread, " ");
  }
  return absl::OkStatus();
}

// Ends each row of an object that `f` sends unfilled with its name; whether
// there is one.
bool MarkUnsent(std::string_view kernel, const FuseFunction &f,
                std::vector<std::string> &rows) {
  std::string site = absl::StrCat(kernel, " ", f.where, "#");
  bool found = false;
  for (std::string &row : rows) {
    if (absl::StartsWith(row, site) && absl::StrContains(row, kUnfilledRow)) {
      absl::StrAppend(&row, kUnsent, NameOf(f.decl));
      found = true;
    }
  }
  return found;
}

// Checks what was read of the function `name`, and marks its rows.
absl::Status RuleOut(std::string_view kernel, const FuseProgram &program,
                     std::string_view name, const ReadFunction &reading,
                     std::vector<std::string> &rows) {
  bool found = false;
  for (const auto &f : program.functions()) {
    if (NameOf(f->decl) == name) {
      RETURN_IF_ERROR(CheckRead(*f, program, reading.sources));
      found = MarkUnsent(kernel, *f, rows) || found;
    }
  }
  if (!found) {
    return FailedPreconditionErrorBuilder()
           << kernel << " " << name
           << " sends nothing unfilled: drop its `read` line";
  }
  return absl::OkStatus();
}

}  // namespace

absl::StatusOr<std::vector<std::string>> Counted(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::string_view root, const ReadFunctions &read,
    std::vector<std::string> rows) {
  FuseProgram program(units, root);
  for (const auto &[name, reading] : read) {
    RETURN_IF_ERROR(RuleOut(kernel, program, name, reading, rows));
    rows.push_back(absl::StrCat(kernel, " counted ", name, " | ",
                                absl::StrJoin(reading.sources, " "), " | ",
                                reading.words));
  }
  return rows;
}

}  // namespace dcfs

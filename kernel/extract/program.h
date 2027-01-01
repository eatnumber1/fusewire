// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The functions of fs/fuse in every unit of a kernel, each with its statements,
// for the checks that look at a whole function and at no path through it
// (copies.h, replies.h).
#ifndef KERNEL_EXTRACT_PROGRAM_H_
#define KERNEL_EXTRACT_PROGRAM_H_

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclBase.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/kernel_functions.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/read_bodies.h"

namespace dcfs {

// Every statement of one declaration, once each, in source order.
class Statements final : public WholeTreeVisitor {
 public:
  bool VisitStmt(const clang::Stmt *absl_nonnull s) override;
  std::vector<const clang::Stmt *> all;

 private:
  absl::flat_hash_set<const clang::Stmt *> seen_;
};

// The record of `type`, or what it points to; null for neither.
const clang::RecordDecl *absl_nullable RecordOf(clang::QualType type);
bool IsRecord(clang::QualType type, std::string_view name);

// The field a member of a struct is: in C it is nothing else.
const clang::FieldDecl *absl_nonnull FieldOf(
    const clang::MemberExpr *absl_nonnull member);
// The name of the record a field belongs to, past those with no name.
std::string_view OwnerOf(const clang::FieldDecl *absl_nonnull field);

// The variable that `e` names, and nothing else; null for anything else.
const clang::VarDecl *absl_nullable NamedVariable(
    const clang::Expr *absl_nonnull e);

// What `s` calls by its name; null when it does not.
const clang::FunctionDecl *absl_nullable CalleeOf(
    const clang::Stmt *absl_nonnull s);
std::string_view NameOf(const clang::FunctionDecl *absl_nonnull f);

// What runs as the variables that `s` declares go out of scope: no statement
// calls it.
std::vector<const clang::FunctionDecl *> CleanupsOf(const clang::Stmt &s);

// The value of each field of an initialised struct, by its name.
absl::btree_map<std::string, const clang::Expr *> FieldsOf(
    const clang::InitListExpr *absl_nonnull list);

// A function with a body in fs/fuse.
struct FuseFunction {
  const clang::FunctionDecl *absl_nonnull decl;
  std::string where = {};  // FILE:FUNC
  std::vector<const clang::Stmt *> stmts = {};
};

class FuseProgram {
 public:
  static constexpr std::array<std::string_view, 1> kFuseFiles = {"fs/fuse/"};

  // `root` is the kernel's tree, which the units' files are named in. The
  // functions are those in the files that begin with one of `within`. `known`
  // are those outside fs/fuse that it may give an object; without it each is,
  // for a test of something else. `bodies` are units that may have the body of
  // one that is not known.
  FuseProgram(std::span<clang::ASTContext *const> units, std::string_view root,
              std::span<const std::string_view> within = kFuseFiles,
              std::optional<std::span<const KernelFunction>> known =
                  KernelFunctions(),
              std::span<clang::ASTContext *const> bodies = {});

  // The file of `d`, in the kernel's tree.
  std::string FileOf(const clang::Decl *absl_nonnull d) const;
  const std::vector<std::unique_ptr<FuseFunction>> &functions() const {
    return functions_;
  }
  // The variables at file scope, of every unit and file.
  const std::vector<const clang::VarDecl *> &variables() const {
    return variables_;
  }
  // The function of fs/fuse that `f` is, in whatever unit; null when it is
  // none, or null.
  const FuseFunction *absl_nullable Ours(
      const clang::FunctionDecl *absl_nullable f) const;
  // The row of the kernel's function that `f` is, by its name, and by the file
  // and the type of each of its declarations; where nobody wrote one, what its
  // body says (read_bodies.h); null for none.
  const KernelFunction *absl_nullable RowOf(
      const clang::FunctionDecl &f) const;
  // The constants of which `f` returns one (read_bodies.h); none where that is
  // not known.
  std::vector<int64_t> ReturnsOf(const clang::FunctionDecl &f) const {
    return bodies_.ReturnsOf(f);
  }
  // Whether the body of `f` says that it does no more than read what it is
  // given, or return an address that it found there.
  bool OnlyReads(const clang::FunctionDecl &f) const;
  // What the body of `f` calls with what it is given, where it does no more than
  // that and read.
  std::optional<CallsBack> CallsBackOf(const clang::FunctionDecl &f) const;
  // The call of an allocator, one of a row, whose result is all that `f`
  // returns, as kzalloc's is; null for none.
  const clang::CallExpr *absl_nullable MadeIn(
      const clang::FunctionDecl &f) const;
  // Why there is no RowOf `f`; empty where nobody can say.
  std::string WhyNoRow(const clang::FunctionDecl &f) const;
  // Whether each declaration of `f` is that of `row`, by its name, file and type.
  bool IsDeclaredAs(const clang::FunctionDecl &f,
                    const KernelFunction &row) const;
  // Whether `f`, which is not one of functions(), does what its name says.
  bool IsKnown(const clang::FunctionDecl &f) const {
    return !known_.has_value() || RowOf(f) != nullptr;
  }
  // Whether `f`, where it has the name of an allocator, is one.
  bool Makes(const clang::FunctionDecl &f) const {
    const KernelFunction *row = RowOf(f);
    return !known_.has_value() ||
           (row != nullptr && row->does == Handling::kMakes);
  }
  // Whether `f`, of fs/fuse or not, has the name of a function of the kernel's
  // headers that it is not.
  bool IsImpostor(const clang::FunctionDecl &f) const;
  // The functions that `f` leads to by calls of a name, and itself.
  absl::flat_hash_set<const FuseFunction *> LedToBy(
      const FuseFunction &f) const;

 private:
  bool IsToRead(const clang::FunctionDecl &f) const;
  const KernelFunction *absl_nullable WrittenRowOf(
      const clang::FunctionDecl &f) const;

  std::string root_;
  std::optional<std::span<const KernelFunction>> known_;
  std::vector<std::unique_ptr<FuseFunction>> functions_;
  std::vector<const clang::VarDecl *> variables_;
  absl::flat_hash_map<const clang::FunctionDecl *, const FuseFunction *>
      by_decl_;
  // The one with external linkage of each name.
  absl::flat_hash_map<std::string, const FuseFunction *> extern_;
  // What was read of bodies so far.
  mutable ReadBodies bodies_;
  mutable absl::flat_hash_map<const clang::FunctionDecl *,
                              std::unique_ptr<KernelFunction>>
      read_;
};

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_PROGRAM_H_

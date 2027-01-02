// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The code that has to do with a count of references (references.h), as it is
// written: who names the count, or what the object that it is in sends, or a
// function that does, and what is written in no way that can be followed.
#ifndef KERNEL_EXTRACT_COUNTED_CODE_H_
#define KERNEL_EXTRACT_COUNTED_CODE_H_

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"

namespace dcfs {

// What is called when a request ends.
inline constexpr std::string_view kEndField = "fuse_args.end";
// What a server knows a file by that it opened.
inline constexpr std::string_view kHandle = "fuse_file.fh";
// Where a file that is open has its object.
inline constexpr std::string_view kPrivateData = "file.private_data";
// The function that sends a request and does not wait. It is not followed: that
// it never runs `end` where it fails is asked of its `end` row (counts.h).
inline constexpr std::string_view kSendsInBackground = "fuse_simple_background";
// The one that sends a request and waits for it (waited_sends.h).
inline constexpr std::string_view kSendsAndWaits = "fuse_simple_request";

// The refcount_t functions that are followed.
bool IsCountCall(std::string_view name);
// Those that give memory with 0 in it.
bool IsZeroedAllocation(std::string_view name);
// The values that `var` is given in `stmts`, those of its function.
std::vector<const clang::Expr *> GivenTo(
    const clang::VarDecl *absl_nonnull var,
    const std::vector<const clang::Stmt *> &stmts);
// What a pointer comes from.
struct Sources {
  // A parameter too: but not NULL, nor new memory known to have 0 in it.
  std::vector<const clang::Expr *> found = {};
  // The variables among it that are given a value in another way than by `=`,
  // as through their address, or that nobody gives one.
  std::vector<const clang::Expr *> unknown = {};
};

// What the pointer `e` comes from in `stmts`, those of a function.
Sources SourcesOf(const clang::Expr *absl_nonnull e,
                  const std::vector<const clang::Stmt *> &stmts,
                  const clang::ASTContext &context);
// The member whose address the first argument of `call` is; null when it is
// none.
const clang::MemberExpr *absl_nullable CountIn(
    const clang::CallExpr *absl_nonnull call);

// A function in a variable at file scope, by the field it is in.
struct TableEntry {
  std::string field;
  const clang::FunctionDecl *absl_nonnull function;
};

class CountedCode {
 public:
  // As FollowReferences has them.
  CountedCode(const clang::FieldDecl *absl_nonnull count,
              std::span<clang::ASTContext *const> units,
              std::span<clang::ASTContext *const> callers,
              std::string_view root);

  // STRUCT.FIELD of the count, and of the pointer to what its object sends.
  const std::string &count() const { return count_; }
  const std::string &sent() const { return sent_; }
  // Why it cannot be followed at all.
  const absl::btree_set<std::string> &refused() const { return refused_; }

  // FILE:NAME
  std::string WhereOf(const clang::NamedDecl *absl_nonnull d) const;
  // The definition of `f`, in whatever unit; null when there is none.
  const clang::FunctionDecl *absl_nullable Defined(
      const clang::FunctionDecl *absl_nullable f) const;
  // The functions of fs/fuse with a body.
  const std::vector<const clang::FunctionDecl *> &functions() const {
    return functions_;
  }
  const std::vector<const clang::Stmt *> &StatementsOf(
      const clang::FunctionDecl *absl_nonnull f) const {
    return statements_.at(f);
  }
  // The variables with functions in them, in the order of the units.
  const std::vector<const clang::VarDecl *> &tables() const { return tables_; }
  // Those of `var`; none when it is no table.
  std::span<const TableEntry> EntriesOf(
      const clang::VarDecl *absl_nonnull var) const;

  // The fields that hold a reference of the memory they are in, STRUCT.FIELD:
  // who stores in one has to do with the count too.
  const absl::btree_set<std::string> &holders() const { return holders_; }
  void SetHolders(absl::btree_set<std::string> holders);
  // Those in what `pointer` points to, and how many bytes into it.
  std::vector<std::pair<std::string, int64_t>> HoldersIn(
      clang::QualType pointer) const;
  // Whether what `pointer` points to has none, but may be a part of a struct
  // that has: then its type does not say what it is in.
  bool IsPartOfHolder(clang::QualType pointer) const;
  bool IsHolder(std::string_view field) const {
    return holders_.contains(field);
  }

  // Whether `f` has to do with the count.
  bool IsRelevant(const clang::FunctionDecl *absl_nullable f) const {
    return relevant_.contains(f);
  }
  // Whether `f` reads a handle, or sends a request and does not wait, or calls
  // one that does.
  bool UsesHandle(const clang::FunctionDecl *absl_nullable f) const {
    return handlers_.contains(f);
  }
  // Whether `f` has to be run: on its own, or else by who calls it.
  bool IsFollowed(const clang::FunctionDecl *absl_nullable f) const {
    return IsRelevant(f) || UsesHandle(f);
  }
  // Whether `callee`, null when it is not known, may store the address that its
  // parameter `index` has somewhere, or give it on. memset does not; nor has
  // anybody one that was in a request, once who waits for that returns.
  bool MayKeep(const clang::FunctionDecl *absl_nullable callee,
               unsigned index) const;
  bool IsObject(clang::QualType pointer) const;
  // Whether `assign` stores an object with the count, or a pointer that may be
  // to one, in a file's private_data.
  bool GivesFile(const clang::BinaryOperator *absl_nonnull assign) const;

  // What is written in no way that is followed, `FILE:FUNC: WHY`.
  absl::btree_set<std::string> Unfollowed() const;
  // The same of a handle: it is only stored in a field.
  absl::btree_set<std::string> HandlesUnfollowed() const;

 private:
  void AddUnit(const clang::ASTContext &unit, bool ours);
  void AddTable(const clang::VarDecl *absl_nonnull var);
  void AddFunction(const clang::FunctionDecl *absl_nonnull f, bool ours);
  bool MayHoldReference(clang::QualType type) const;
  // Adds to `found` each function with a statement that `matters`, until there
  // is no more, as that may ask `found`.
  void Spread(
      absl::flat_hash_set<const clang::FunctionDecl *> &found,
      absl::FunctionRef<bool(const clang::Stmt *absl_nonnull)> matters) const;
  bool MattersToHandles(const clang::Stmt *absl_nonnull s) const;
  bool Matters(const clang::Stmt *absl_nonnull s) const;
  bool NamesRelevant(const clang::DeclRefExpr *absl_nonnull ref) const;
  bool HasReference(clang::QualType type) const;
  bool CopiesReference(const clang::Stmt *absl_nonnull s) const;
  bool DeclaresHolder(const clang::Stmt *absl_nonnull s) const;
  bool RenamesHolder(const clang::Stmt *absl_nonnull s) const;
  bool SharesHolder(const clang::FieldDecl *absl_nonnull field) const;
  // Why `s`, of a function that uses the count and what holds a reference as
  // is followed in `followed`, is written in no such way; empty when it is.
  std::string_view WhyNot(
      const clang::Stmt *absl_nonnull s,
      const absl::flat_hash_set<const clang::Stmt *> &followed) const;
  std::string_view WhyNotField(const clang::FieldDecl *absl_nonnull field,
                               bool followed) const;
  // The expressions that new memory for a struct that holds a reference comes
  // from in `cast`, of `f`, but for one known to have 0 in it.
  std::vector<const clang::Expr *> UnzeroedIn(
      const clang::CastExpr *absl_nonnull cast,
      const clang::FunctionDecl *absl_nonnull f) const;

  std::string count_;
  std::string object_;  // STRUCT
  std::string sent_;
  std::string root_;
  absl::btree_set<std::string> refused_;

  std::vector<const clang::FunctionDecl *> functions_;
  absl::flat_hash_map<const clang::FunctionDecl *,
                      std::vector<const clang::Stmt *>>
      statements_;
  // The one with external linkage of each name.
  absl::flat_hash_map<std::string, const clang::FunctionDecl *> extern_;
  std::vector<const clang::VarDecl *> tables_;
  absl::flat_hash_map<const clang::VarDecl *, std::vector<TableEntry>> entries_;

  absl::btree_set<std::string> holders_;
  std::vector<clang::QualType> records_;  // those of fs/fuse
  std::vector<clang::QualType> wholes_;   // those that may hold a reference
  absl::flat_hash_set<const clang::FunctionDecl *> relevant_;
  absl::flat_hash_set<const clang::FunctionDecl *> handlers_;
};

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_COUNTED_CODE_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which values of fs/fuse are made of what the daemon wrote (replies.h).
#ifndef KERNEL_EXTRACT_SAID_H_
#define KERNEL_EXTRACT_SAID_H_

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/statusor.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"

namespace dcfs {

// The records of the kernel's include/uapi/linux/fuse.h that the daemon writes.
// Fails on one whose name does not say who writes it, and that said.cc does not
// list.
absl::StatusOr<absl::flat_hash_set<std::string>> SaidRecords(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    const FuseProgram &program);

// What a store changes: a field of whatever object, or a local; neither for
// what is not read.
struct Place {
  const clang::FieldDecl *absl_nullable field = nullptr;
  const clang::VarDecl *absl_nullable var = nullptr;
  bool through = false;  // what the local points to, or an element of it
};

// Which values of fs/fuse are made of what the daemon wrote: a field of a
// record it writes, wherever that is; the locals, the parameters and the
// results that are given such a value, or a pointer to one; and the fields of
// fs/fuse's own structs, or of the VFS's inode, dentry and super_block, that
// are; and those that are set only where a condition on such a value says so
// (`fc->no_open = 1` after an ENOSYS), which is how the kernel keeps what an
// answer said for the next request. A local that is a flag is given one so too
// (`ok = false`), and so is what a function returns that only says yes or no.
class Said {
 public:
  Said(const FuseProgram &program, absl::flat_hash_set<std::string> records,
       ErrorNames errors);

  // Whether `e`, of `f`, is made of what the daemon wrote.
  bool Has(const clang::Expr *absl_nonnull e, const FuseFunction &f) const {
    return Look(e, f, /*for_flow=*/false) || AsksWhatIsFound(e, f);
  }

  // The fields that keep it, each `STRUCT.FIELD`, of those that `e` reads.
  absl::btree_set<std::string> KeptIn(const clang::Expr *absl_nonnull e) const;

  // Whether `s`, of `f`, is run only where a condition on such a value says so.
  bool IsUnder(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  // Those of Paths::Around that are on such a value.
  std::vector<Paths::Side> Around(const clang::Stmt *absl_nonnull branch,
                                  const clang::Expr *absl_nonnull asks,
                                  const FuseFunction &f, bool past = false);
  // What `s`, of `f`, stores in, when that is what the daemon wrote, or a
  // condition on it decides that `s` is run, and the value is not followed from
  // there: each `FORM | STRUCT.FIELD`, or `FORM | TYPE` of a local.
  std::vector<std::string> Unfollowed(const clang::Stmt *absl_nonnull s,
                                      const FuseFunction &f);
  // From now on it is followed from there too.
  void FollowAll();

  const Paths &PathsOf(const FuseFunction &f) { return paths_.Of(f); }
  const FuseProgram &program() const { return program_; }

 private:
  bool IsSaidRecord(clang::QualType type) const {
    const clang::RecordDecl *record = RecordOf(type);
    return record != nullptr && records_.contains(record->getName().str());
  }
  std::optional<bool> IsSaid(const clang::Stmt *absl_nonnull s,
                             const FuseFunction &f, bool for_flow) const;
  std::optional<bool> IsGiven(const clang::CallExpr &call,
                              const FuseFunction &f) const;
  bool Look(const clang::Expr *absl_nonnull e, const FuseFunction &f,
            bool for_flow) const;
  void AddParts(const clang::Stmt *absl_nonnull s,
                std::vector<const clang::Stmt *> &work) const;
  bool MayCarry(clang::QualType type) const;
  bool Give(const clang::VarDecl *absl_nullable to,
            const clang::Expr *absl_nullable value, const FuseFunction &f);
  bool GivesError(const clang::Expr *absl_nonnull value,
                  const FuseFunction &f) const;
  bool GiveBy(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  bool GiveNumber(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  bool GiveCallee(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  bool IsFound(const clang::Expr *absl_nonnull pointer,
               const FuseFunction &f) const;
  bool AsksWhatIsFound(const clang::Expr *absl_nonnull e,
                       const FuseFunction &f) const;
  bool Tells(const clang::Expr *absl_nonnull condition,
             const FuseFunction &f) const;
  // Whether a condition on what the daemon wrote decides that `s` is run,
  // also one whose other side refuses.
  bool UnderAll(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  bool IsForItsNumber(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  bool IsOfOneRequest(const clang::RecordDecl *absl_nonnull record) const;
  void NoteCalls(const std::vector<const clang::Stmt *> &stmts,
                 const FuseFunction *absl_nullable by,
                 absl::flat_hash_set<const FuseFunction *> &handed);
  void NoteLocals(const clang::Stmt &s);
  void NoteError(const clang::VarDecl *absl_nullable var,
                 const clang::Expr *absl_nullable value);
  void NoteDeclared(const clang::DeclStmt &declared);
  void NoteFlags(const FuseFunction &f);
  bool GiveFlag(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  // IsUnder, by a condition of `f` itself.
  bool IsUnderHere(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  bool Find(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  bool IsNoMatter(const clang::FieldDecl &field) const;
  std::string_view FormOf(const clang::Stmt *absl_nonnull s,
                          const clang::FieldDecl &field) const;
  bool IsFollowed(const clang::Stmt *absl_nonnull s,
                  const clang::FieldDecl &field, const FuseFunction &f);
  bool Chooses(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  bool IsChosen(const clang::Stmt *absl_nonnull s, const clang::VarDecl &to,
                const FuseFunction &f);
  const clang::RecordDecl *absl_nullable WholeUnfollowed(
      const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  bool IsNameless(const Place &place, const FuseFunction &f) const;
  std::vector<clang::QualType> LedTo(const clang::Stmt *absl_nonnull s,
                                     const FuseFunction &f);
  std::optional<clang::QualType> GivenAway(const clang::CallExpr &call,
                                           const clang::Expr &argument,
                                           const FuseFunction &f);
  bool KeepNameless(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  void NoteAddress(const clang::Stmt &s);
  bool Keep(const clang::Stmt *absl_nonnull s, const FuseFunction &f);
  bool GivePlace(const Place &place);
  bool NoteCallees();
  bool Grow();

  const FuseProgram &program_;
  absl::flat_hash_set<std::string> records_;
  ErrorNames errors_;
  absl::flat_hash_set<const clang::VarDecl *> variables_;
  absl::flat_hash_set<const FuseFunction *> results_;
  // Where each local is declared, and those that may have an error, and the
  // functions that may return one (NoteFlags).
  absl::flat_hash_map<const clang::VarDecl *, const clang::Stmt *> declared_;
  absl::flat_hash_set<const clang::VarDecl *> errors_in_;
  absl::flat_hash_set<const FuseFunction *> returns_errors_;
  // Those that return an error that is, as a pointer (ERR_PTR).
  absl::flat_hash_set<const FuseFunction *> fails_;
  absl::flat_hash_set<std::string> kept_;  // `STRUCT.FIELD`
  // The parameters that a function stores such a value through.
  absl::flat_hash_set<const clang::ParmVarDecl *> given_back_;
  // The structs of fs/fuse that a function has a variable of.
  absl::flat_hash_set<std::string> own_;
  // Pointers that a function gave for a value the daemon wrote, as the request
  // that has a number: null for one that nothing has.
  absl::flat_hash_set<const clang::VarDecl *> found_;
  absl::flat_hash_set<const FuseFunction *> finds_;  // and what returns one
  // The functions that are called only where a condition says so.
  absl::flat_hash_set<const FuseFunction *> under_;
  // Where each function is called; none for one that a table has, or a request
  // as what is run at its end.
  struct Call {
    const clang::Stmt *absl_nonnull at;
    const FuseFunction *absl_nonnull by;
  };
  absl::flat_hash_map<const FuseFunction *, std::vector<Call>> calls_;
  AllPaths paths_;
  bool all_ = false;  // FollowAll
  // The fields whose addresses fs/fuse takes, by their types, and the types of
  // what it stores by a pointer that is not followed back (KeepNameless).
  absl::flat_hash_map<std::string, absl::btree_set<std::string>> pointed_;
  absl::flat_hash_set<std::string> led_to_;
  absl::flat_hash_map<const clang::Stmt *, std::vector<const clang::Expr *>>
      deciding_;
};

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_SAID_H_

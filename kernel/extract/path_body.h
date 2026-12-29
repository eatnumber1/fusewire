// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// A function's CFG as who follows references goes through it (references.h):
// what of its expressions and variables is still of use at each point, so that
// two paths that differ in the rest alone are one. And what an expression of
// it is, as it is written.
#ifndef KERNEL_EXTRACT_PATH_BODY_H_
#define KERNEL_EXTRACT_PATH_BODY_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"

namespace dcfs {

struct PathBody {
  // Null where Clang builds none.
  absl_nullable std::unique_ptr<clang::CFG> cfg = nullptr;
  // The expressions whose value is used, but for parentheses.
  absl::flat_hash_set<const clang::Stmt *> used = {};
  absl::flat_hash_set<const clang::Stmt *> arms = {};  // of `a ? b : c`,
  // and the `b` of `a || b`
  // The variables whose value may still be used, at the start of each block.
  absl::flat_hash_map<const clang::CFGBlock *,
                      absl::flat_hash_set<const clang::VarDecl *>>
      live = {};
  // The blocks that a path can come back to.
  absl::flat_hash_set<const clang::CFGBlock *> in_loops = {};
};

absl_nonnull std::unique_ptr<PathBody> PathBodyOf(
    const clang::FunctionDecl *absl_nonnull f);

// The last expression of `({ ... })`, which is its value; null when it has
// none.
const clang::Expr *absl_nullable LastOf(const clang::StmtExpr *absl_nonnull e);
// `x.f` or `x->f`, when `e` is one.
const clang::MemberExpr *absl_nullable MemberOf(
    const clang::Expr *absl_nonnull e);
// The expression whose address `e` takes; null when it takes none.
const clang::Expr *absl_nullable AddressedBy(const clang::Expr *absl_nonnull e);
std::optional<int64_t> ConstantOf(const clang::Expr *absl_nonnull e,
                                  const clang::ASTContext &context);

// 1 for a type that has no size.
int64_t SizeOf(clang::QualType type, const clang::ASTContext &context);
int64_t OffsetOf(const clang::FieldDecl *absl_nonnull field);
// Where `field` is in what a runner knows of its struct: its offset, but that a
// bit-field has a place of its own beside the others of its byte.
int64_t PlaceOf(const clang::FieldDecl *absl_nonnull field);
// Where the bit `number` of what is `at` bytes into a struct is, the same way.
int64_t PlaceOfBit(int64_t at, int64_t number);
// The field `name` of `record`; null when it has none, or there is none.
const clang::FieldDecl *absl_nullable FieldNamed(
    const clang::RecordDecl *absl_nullable record, std::string_view name);
// STRUCT.FIELD
std::string NameOfField(const clang::FieldDecl *absl_nonnull field);
// The same of the field that `lvalue` is; empty when it is none.
std::string NameOfLvalue(const clang::Expr *absl_nonnull lvalue);

// Some bits of what a runner knows of some memory: `to` is the first past them.
struct PathRange {
  int64_t from = 0;
  int64_t to = 0;

  bool operator==(const PathRange &) const = default;
  bool Meets(const PathRange &other) const {
    return from < other.to && other.from < to;
  }
};
// The `bits` bits at `place`.
PathRange RangeOf(int64_t place, int64_t bits);
int64_t WidthOf(const clang::FieldDecl *absl_nonnull field);  // in bits
int64_t WidthOf(const clang::Expr *absl_nonnull lvalue,
                const clang::ASTContext &context);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_PATH_BODY_H_

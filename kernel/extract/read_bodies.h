// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a function outside fs/fuse does with an address that it is given, from
// its body, where the unit has that: in place of a row that somebody wrote
// (kernel_functions.h). It may compare the address, reach fields by their names
// and keep it, so it changes only fields of the types that it names. All else
// is refused: another type for it, arithmetic, assembly that has it, a copy of a
// struct, and a call of what has neither a body nor a row.
#ifndef KERNEL_EXTRACT_READ_BODIES_H_
#define KERNEL_EXTRACT_READ_BODIES_H_

#include <optional>
#include <span>
#include <string>
#include <variant>

#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "kernel/extract/kernel_functions.h"

namespace dcfs {

// container_of: the field that the address is of, in a struct that it makes the
// address of, and the address.
struct Container {
  const clang::FieldDecl *absl_nullable field = nullptr;
  const clang::Expr *absl_nullable address = nullptr;
};

// The container_of that `e` is; no field for none.
Container ContainerIn(const clang::Expr *absl_nullable e);

// A parameter that is called with another one, in one place, and the other.
struct CallsBack {
  unsigned function = 0;
  unsigned address = 0;
};

struct BodyUse {
  // Else `does` is kReads or kKeeps.
  bool is_known = false;
  Handling does = Handling::kReads;
  bool returns = false;      // an address, which is one that it was given or
                             // loaded through it
  std::string why_not = {};  // who does what, by the way there
  // Where that is all that is not known, and the rest only reads.
  std::optional<CallsBack> calls_back = {};
};

class ReadBodies {
 public:
  using Row = absl::AnyInvocable<const KernelFunction *absl_nullable(
      const clang::FunctionDecl &)>;

  // `row` is what is written of a function that is not to be read. `more` are
  // units beside that of the caller that have bodies.
  explicit ReadBodies(Row row,
                      std::span<clang::ASTContext *const> more = {});

  BodyUse Of(const clang::FunctionDecl &f);

  // The constants of which `f` returns one, by its body. None where it may
  // return something else, or that is not known.
  std::vector<int64_t> ReturnsOf(const clang::FunctionDecl &f) const;

  // What Of has found of `f`; null where it has not looked yet.
  const BodyUse *absl_nullable Found(const clang::FunctionDecl &f) const;

 private:
  const clang::FunctionDecl *absl_nonnull KeyOf(
      const clang::FunctionDecl &f) const;
  // What `f` does, or the function that is to be looked at first.
  std::variant<BodyUse, const clang::FunctionDecl *absl_nonnull> Look(
      const clang::FunctionDecl &f);
  const clang::FunctionDecl *absl_nullable BodyOf(
      const clang::FunctionDecl &f) const;

  Row row_;
  absl::flat_hash_map<std::string, const clang::FunctionDecl *> more_ = {};
  absl::flat_hash_map<const clang::FunctionDecl *, BodyUse> uses_ = {};
};

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_READ_BODIES_H_

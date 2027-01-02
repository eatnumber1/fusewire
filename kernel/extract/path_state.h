// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What is known at one point of one path through a function and those that
// called it, for who follows the references that a count counts
// (references.h): abstract values, and the memory they are in.
#ifndef KERNEL_EXTRACT_PATH_STATE_H_
#define KERNEL_EXTRACT_PATH_STATE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/path_body.h"

namespace dcfs {

// An abstract value, or the address of an lvalue.
struct PathValue {
  enum class Kind : uint8_t {
    kAny,
    kInt,      // `n`
    kNonZero,  // some number but 0, of `n` bits; of any where `n` is 0
    kError,    // ERR_PTR of one
    kPointer,  // `n` bytes past the start of `base`, or a number not known
    kWithin,   // somewhere in `base`
    kTruth,    // whether what `n` past `base` is is not 0, or is, by `negated`
    kStatic    // `n` bytes into `decl`, a function or a variable at file scope
  };
  Kind kind = Kind::kAny;
  int64_t n = 0;
  int base = -1;
  bool negated = false;
  const clang::ValueDecl *absl_nullable decl = nullptr;

  static PathValue Int(int64_t n) { return {.kind = Kind::kInt, .n = n}; }
  static PathValue NonZero(int64_t bits = 0) {
    return {.kind = Kind::kNonZero, .n = bits};
  }
  static PathValue At(int base, int64_t n) {
    return {.kind = Kind::kPointer, .n = n, .base = base};
  }
  bool IsZero() const { return kind == Kind::kInt && n == 0; }
};

// A base (PathState::bases), and how far into it.
using PathCell = std::pair<int, int64_t>;

// What is known of what a pointer or a number that is not known is, or of a
// local variable.
struct PathBase {
  const clang::VarDecl *absl_nullable var = nullptr;  // the local variable
  bool nonzero = false;
  bool zeroed = false;     // where no cell says so, it is 0
  bool allocated = false;  // by a call on this path
  // Of an object with the count, which is `at` bytes past the base:
  std::optional<int64_t> at = std::nullopt;
  int first = 0;         // whether this path has the reference it was made with
  int taken = 0;         // the references this path took, and has
  bool counted = false;  // its count was set
  bool filled = false;   // a request was made of what it sends
  bool empty = false;    // it has nothing to send
  bool ended = false;    // its count did, on this path
  bool dropped = false;  // the reference it was made with was, on this path
  bool in_file = false;  // it was stored in a file's private_data
  bool own = false;      // nobody else stores in this memory
  // Of a file, or of its f_mode: whether it has FMODE_OPENED (opened_files.h).
  std::optional<bool> opened = std::nullopt;
  // Of memory that is `allocated`, as others' is asked none of this: whether
  // somebody else has it now, whether a reference may ever have been stored in
  // it, and whether one is in it that nobody else has.
  bool given = false;
  bool may_hold = false;
  bool holds = false;
  // Of other memory: whether this path stored one in it for who has it.
  bool lent = false;
  // The function that this path said is to end the request in this memory, and
  // whether it said one that is not known.
  const clang::FunctionDecl *absl_nullable end = nullptr;
  bool other_end = false;
  // Of an object with the count, who keeps it but for the references of this
  // path: who calls or the VFS, or the memory that holds one each, in order.
  // And the file whose private_data it is.
  bool kept = false;
  std::vector<int> held_by = {};
  int of_file = -1;
  // Of such an object or a file: whether the VFS keeps it for a kiocb.
  bool of_kiocb = false;
  // Of a number, the object whose handle it is; and of memory, those whose
  // handle was stored in it, in order.
  int handle_of = -1;
  std::vector<int> handles = {};
  // Whether the address of this variable went where this path does not follow.
  bool away = false;
  bool was_read = false;  // on this path, which an error cannot be
  int sent_by = -1;       // of what such an object sends, that object
  // Where in memory that others have it was loaded from, and the field.
  std::optional<PathCell> from = std::nullopt;
  // Or, where who runs it names memory, its name.
  std::string field = {};
  // What was stored over, and is not known; PathState::Put.
  std::vector<PathRange> lost = {};
};

struct PathFrame {
  absl::btree_map<const clang::Stmt *, PathValue> values = {};
  absl::btree_map<const clang::VarDecl *, int> locals = {};
  PathValue returned = {};
};

// A pointer to an object with the count, stored in a field that holds a
// reference, whose reference is yet to be found; or, of a reference that was
// dropped, the memory that is yet to be freed.
struct PathDebt {
  PathCell cell;
  int object = -1;
  std::string field = {};
};

struct PathState {
  absl::btree_map<int, PathBase> bases = {};
  absl::btree_map<PathCell, PathValue> cells = {};
  absl::btree_map<PathCell, int64_t> widths = {};  // in bits, by Put
  std::vector<PathFrame> frames = {};
  std::vector<PathDebt> stored = {};  // to find a reference for
  std::vector<PathDebt> unfreed = {};
  std::vector<std::string> copied = {};  // what was copied out, in order
  int next = 0;
  bool gave = false;    // a reference is left with who called
  bool filed = false;   // one is left with a file
  bool closed = false;  // an object of a file's was dropped

  int NewBase(PathBase b = {});
  PathValue New(PathBase b = {});
  bool IsLocal(int base) const { return bases.at(base).var != nullptr; }
  // Whether `b`, which nothing leads to or a path ends with, has a reference
  // that is nobody's then, or whoever calls has it.
  static bool IsLeft(const PathBase &b) {
    return b.first + b.taken > 0 || b.holds;
  }
  bool IsShared(int base) const {
    return !IsLocal(base) && !bases.at(base).own;
  }

  // The cells of `base`, in the order of where they are.
  std::vector<std::pair<PathCell, PathValue>> CellsOf(int base) const;
  // The bases of the variables of functions that `v` leads to.
  absl::btree_set<int> LocalsFrom(const PathValue &v) const;
  // Forgets the cells that are `so`.
  template <typename Predicate>
  void EraseCells(Predicate so) {
    absl::erase_if(cells, so);
  }
  // Stores `v`, of `bits` bits, in `cell`: what it is over in part is not known
  // from then on.
  void Put(PathCell cell, int64_t bits, const PathValue &v);
  // Something was stored somewhere in `base`.
  void Lose(int base);
  // Something was stored in the `bits` bits in `cell`.
  void Lose(PathCell cell, int64_t bits);
  // What the `bits` bits in `cell` have by Put, or as they were zeroed; kAny
  // where some of them were stored over; nothing where they are as they were.
  std::optional<PathValue> Held(PathCell cell, int64_t bits) const;

  // Forgets what memory that others may have holds.
  void DropShared();

  // The memory that who is given `arguments` has, where what variables of
  // functions have is no more known.
  absl::btree_set<int> Give(const std::vector<PathValue> &arguments);

  // The value of `e` in the function that runs.
  PathValue Get(const clang::Expr *absl_nonnull e) const;
  // Where `var`, one of its variables, is.
  int LocalOf(const clang::VarDecl *absl_nonnull var);

  // Whether `v` is not 0; nothing when that is not known.
  std::optional<bool> Truth(const PathValue &v) const;
  // `v` as 0 or 1, or its opposite.
  PathValue TruthOf(PathValue v, bool negate) const;
  // Learns that `v` is not 0, or is; whether that may be.
  bool Learn(const PathValue &v, bool nonzero);

  // Gives each base another name, in the order they are reached, and drops
  // those that are not: two states that differ in names alone are one.
  void Rename();
  // The state as one string, once it is renamed.
  std::string Key() const;
};

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_PATH_STATE_H_

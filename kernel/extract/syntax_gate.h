// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Parameterized transitive type closure (`TrackedTypes`), canonical kernel
// idiom matchers (`container_of`, allocator macros, `WRITE_ONCE`), and a
// refuse-by-default AST syntax gate (`RunSyntaxGate`) for `kernel/extract`.
// Every unlisted C form touching a tracked type is refused by default;
// field-address offsets outside `container_of`, byte copies, and inconsistent
// or raw `void *` uses of opaque slots are refused across all of `fs/fuse`.
#ifndef KERNEL_EXTRACT_SYNTAX_GATE_H_
#define KERNEL_EXTRACT_SYNTAX_GATE_H_

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/SourceLocation.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/program.h"

namespace dcfs {

// ---- Basic AST and type helpers ----

// Source line suffix `:LINE` at the expansion location of `s`.
std::string LocationText(const clang::Stmt *absl_nonnull s,
                         const clang::ASTContext &ctx);

// Whether `e` is a compile-time zero/null pointer expression.
bool IsNullExpr(const clang::Expr *absl_nonnull e,
                const clang::ASTContext &ctx);

// Whether `t` is canonically `void *` (ignoring pointee qualifiers).
bool IsVoidPtrType(clang::QualType t);

// Whether `p`, the parent of `e`, only asks whether the pointer `e` is null or
// is another.
bool IsPtrComparisonParent(const clang::Stmt *absl_nonnull p,
                           const clang::Expr *absl_nonnull e);

// Whether `name` ends with `memcpy` or `memmove` / `memset`.
bool IsByteCopyName(std::string_view name);
bool IsMemsetName(std::string_view name);

// Whether `v` is a linker-discarded marker global (`.discard.*`, such as
// `EXPORT_SYMBOL`'s `.discard.addressable`).
bool IsDiscardedGlobal(const clang::VarDecl *absl_nonnull v);

// Strips pointers, arrays, `_Atomic`, typedefs, and parens from `t`.
// Safe when `t` is null (returns null).
clang::QualType UnwrapType(clang::QualType t);

// Canonical definition of `r` if present, otherwise `r->getCanonicalDecl()`.
const clang::RecordDecl *absl_nonnull CanonicalRecord(
    const clang::RecordDecl *absl_nonnull r);

// Stable key for `r` (its tag name if named, or a pointer-keyed anonymous key
// for unnamed records/unions).
std::string RecordKey(const clang::RecordDecl *absl_nonnull r);

// Collects parent pointers for every statement in a subtree.
class ParentCollector final : public WholeTreeVisitor {
 public:
  bool TraverseStmt(const clang::Stmt *absl_nullable s) override;
  absl::flat_hash_map<const clang::Stmt *, const clang::Stmt *> parent;

 private:
  std::vector<const clang::Stmt *> stack_;
};

// Nearest ancestor of `s` past `ParenExpr` and `ImplicitCastExpr` (or `s`
// itself if `s` has no parent in `parent`).
const clang::Stmt *absl_nonnull ParentPast(
    const clang::Stmt *absl_nonnull s,
    const absl::flat_hash_map<const clang::Stmt *, const clang::Stmt *>
        &parent);

// ---- Parameterized transitive type closure ----

struct RootTypeSpec {
  std::string name;               // Record tag name (e.g. "fuse_file", "file")
  bool track_pointers = true;     // Follow pointer fields transitively
  bool track_cb_tables = false;   // Include callback tables taking tracked ptrs
  // Record names whose pointer fields to this root do not propagate `ptr_mask`.
  absl::flat_hash_set<std::string> no_ptr_from = {};
};

struct TrackedTypeInfo {
  uint32_t val_mask = 0;  // bit i: is or holds root i by value
  uint32_t ptr_mask = 0;  // bit i: holds a pointer leading to root i
  bool has_cb_table = false;

  uint32_t mask() const { return val_mask | ptr_mask; }
  bool tracked() const { return val_mask != 0 || ptr_mask != 0 || has_cb_table; }
};

class TrackedTypes {
 public:
  static TrackedTypes Build(std::span<clang::ASTContext *const> units,
                            std::span<const RootTypeSpec> roots);

  TrackedTypeInfo InfoOfRecord(const clang::RecordDecl *absl_nullable r) const;
  TrackedTypeInfo InfoOfType(clang::QualType t) const;

  bool IsTracked(clang::QualType t) const { return InfoOfType(t).tracked(); }
  bool IsNonCbTracked(clang::QualType t) const {
    return InfoOfType(t).mask() != 0;
  }
  bool HasValBit(clang::QualType t, unsigned bit) const {
    return (InfoOfType(t).val_mask & (uint32_t{1} << bit)) != 0;
  }
  bool HasAnyBit(clang::QualType t, unsigned bit) const {
    return (InfoOfType(t).mask() & (uint32_t{1} << bit)) != 0;
  }
  bool IsDirectRoot(clang::QualType t, unsigned bit) const;

  const std::vector<RootTypeSpec> &roots() const { return roots_; }
  const absl::flat_hash_map<std::string, TrackedTypeInfo> &records() const {
    return records_;
  }
  const std::vector<const clang::RecordDecl *> &all_records() const {
    return all_records_;
  }

 private:
  std::vector<RootTypeSpec> roots_;
  absl::flat_hash_map<std::string, TrackedTypeInfo> records_;
  std::vector<const clang::RecordDecl *> all_records_;
};

// ---- Canonical kernel idiom matchers ----

// Whether `outer` (starting at `start_off` bytes) has a field (recursing into
// nested records) at `target_off` whose unqualified canonical type equals
// `inner_type`.
bool HasFieldAtOffset(const clang::RecordDecl *absl_nonnull outer,
                      int64_t target_off, clang::QualType inner_type,
                      int64_t start_off = 0);

struct ContainerOfInfo {
  const clang::Expr *absl_nonnull src_ptr;
  // `src_ptr`, or the local that has its value, as the offset is taken from it.
  const clang::Expr *absl_nonnull base;
  const clang::RecordDecl *absl_nonnull outer;
  int64_t offset;
  // The cast from `void *` that gives the object; null when it is from another
  // type, which no idiom of the kernels does.
  const clang::CastExpr *absl_nullable cast;
};

// Linux `container_of(ptr, type, member)` statement-expression form.
std::optional<ContainerOfInfo> CanonicalContainerOf(
    const clang::StmtExpr *absl_nonnull se, const clang::ASTContext &ctx);

// Direct non-StmtExpr `container_of` form:
// `(Outer *)((char *)ptr - nonneg_off)` or implicit cast from
// `(void *)((char *)ptr - nonneg_off)` to `Outer *`, verified with
// `HasFieldAtOffset(outer, off, *ptr)`.
std::optional<ContainerOfInfo> CanonicalDirectContainerOf(
    const clang::CastExpr *absl_nonnull cast, const clang::ASTContext &ctx);

// Linux `list_first_entry_or_null` statement-expression form.
std::optional<ContainerOfInfo> IsListFirstEntryOrNull(
    const clang::StmtExpr *absl_nonnull se, const clang::ASTContext &ctx);

// Linux `RB_CLEAR_NODE(&x->f)` / `RB_EMPTY_NODE(&x->f)`:
// `(&x->f)->__rb_parent_color =/== (unsigned long)(&x->f)`. Gives the address
// on the right, which is cast to a number; null when it is not of the very
// member on the left, or when an assignment gives that number on.
const clang::UnaryOperator *absl_nullable MatchRbNodeSelfOp(
    const clang::BinaryOperator *absl_nonnull bin, const clang::ASTContext &ctx,
    const absl::flat_hash_map<const clang::Stmt *, const clang::Stmt *>
        &parent);

// Whether `e` is a pure bitwise-OR of `1 << BIT` / literals / flag vars;
// sets `found` to true only for an unshifted `1 << bit_name` term.
bool PureBitOrHas(const clang::Expr *absl_nonnull e, std::string_view bit_name,
                  bool &found, const clang::ASTContext &ctx);

// Whether `call` to header-declared allocator `callee` (never defined in
// `fs/fuse`) is a known kernel allocator call; returns `true` if it zeroes
// memory, `false` if non-zeroing, `std::nullopt` if not an allocator.
std::optional<bool> AllocCallZeroed(const clang::CallExpr *absl_nonnull call,
                                    const clang::FunctionDecl *absl_nonnull callee,
                                    const FuseProgram &prog,
                                    const clang::ASTContext &ctx);

// Linux `alloc_hooks(kzalloc_noprof(...))` / `kzalloc_obj(...)` StmtExpr form.
std::optional<bool> AllocStmtExprZeroed(const clang::StmtExpr *absl_nonnull se,
                                        const FuseProgram &prog,
                                        const TrackedTypes &types,
                                        const clang::ASTContext &ctx);

// Linux `WRITE_ONCE(x->ops, &const_table)` DoStmt form for callback tables: its
// cast that adds volatile, or null.
const clang::CastExpr *absl_nullable WriteOnceConstCbTableCast(
    const clang::Stmt *absl_nonnull root, const TrackedTypes &types,
    const clang::ASTContext &ctx);

// Linux `io_uring_cmd_to_pdu` comma macro `(BUILD_BUG_ON_ZERO(...), expr)`.
bool IsSafeListComma(const clang::BinaryOperator *absl_nonnull bin,
                     const TrackedTypes &types);

// ---- Refuse-by-default syntax gate ----

struct OpaqueStoreRecord {
  std::string where;
  // Null for what a global is initialised with.
  const FuseFunction *absl_nullable fn;
  std::string slot;
  clang::QualType rhs_type;
  bool is_null = false;
};

struct SyntaxGateConfig {
  // Names of functions defined in external caller units (e.g. fs/iomap).
  absl::flat_hash_set<std::string> caller_defs = {};
  // Functions in `fs/fuse` whose address must not escape into unverified ops.
  absl::flat_hash_set<const FuseFunction *> sensitive_fns = {};
  // File-scope callback table variables to enforce const/non-aliasing rules on.
  absl::flat_hash_set<const clang::VarDecl *> cb_table_vars = {};

  // Explicit `RECORD.FIELD` `void *` slots (e.g. `file.private_data`).
  // Tracked-pointer stores into `void *` fields are accepted only for slots on
  // this list (and verified for single-type consistency and absence of raw
  // `void *` reads, with disjoint `file_operations` for `file.private_data`).
  absl::flat_hash_set<std::string> opaque_slots = {};
  // `RECORD.FIELD TYPE`: a slot whose objects of other owners are read as TYPE.
  // That such an object is none that is tracked is taken for granted.
  absl::flat_hash_set<std::string> slot_types_of_others = {};
  // `RECORD.FIELD` slots for a `const void *` of which no more is copied than the
  // `size` beside it says. The address of a part of a tracked object may be
  // stored there with a size that the part has.
  absl::flat_hash_set<std::string> sized_slots = {};
  // `FUNCTION TYPE`: what the cleanup attribute may call with a variable of
  // that tracked type, none of fs/fuse's own.
  absl::flat_hash_set<std::string> cleanups = {};
  // Allow verified `cb_param:<where>` static-callback `void *` parameters.
  bool allow_cb_void_params = false;

  // Which `RECORD.FIELD` slot a function of others fills with its argument of a
  // number, from 0: `FUNCTION NUMBER`.
  absl::flat_hash_map<std::string, std::string> slots_filled_by = {};
  // Structs of others with a union of which another field tells what it has.
  // That such a field is asked first is taken for granted.
  absl::flat_hash_set<std::string> structs_that_tell = {};
  // Unions, by RecordKey, whose members the caller has compared itself.
  absl::flat_hash_set<std::string> unions_checked = {};
  // `RECORD.FIELD` of which the caller has checked each use itself, that of its
  // address too.
  absl::flat_hash_set<std::string> fields_checked = {};
  // `RECORD.FIELD TYPE`: bytes of a struct of others that are used as a TYPE.
  // That whoever stores there stores a TYPE is taken for granted.
  absl::flat_hash_set<std::string> bytes_used_as = {};
  // Functions that copy, to or from the address that their parameter `at` is,
  // no more than their parameter `size` says, both from 0. That they do not is
  // taken for granted.
  struct SizedParameter {
    unsigned at = 0;
    unsigned size = 0;
  };
  absl::flat_hash_map<std::string, SizedParameter> sized_parameters = {};
  // `RECORD.FIELD`, pointers to functions: the caller follows each call through
  // them, and runs each function that is stored there.
  absl::flat_hash_set<std::string> calls_followed = {};
  // Whether the caller asks of each of SyntaxGateResult::error_calls that it
  // is only reached with an error.
  bool errors_followed = false;
  // Whether container_of may be given the address of a tracked object, as of
  // the fuse_args in a fuse_io_args; the caller follows what it gives.
  bool allow_container_of_tracked = false;
  // Macros, of whose functions and variables nothing is asked: that they only
  // read what they are given is taken for granted.
  absl::flat_hash_set<std::string> macros_that_read = {};

  // Bitmask of roots whose typed pointers `struct T *` (never `void *` and
  // never byte-copy calls) may be passed to external kernel declarations.
  uint32_t allow_typed_external_roots = 0;
  // Exact external function names allowed to receive tracked pointers or field
  // addresses without escaping.
  absl::flat_hash_set<std::string> allowed_external_calls = {};

  // Bitmask of roots: a struct that holds one, or a pointer to one, is allowed
  // in `memset(p, 0, SIZE)`.
  uint32_t allow_zero_memset_roots = 0;
  // Allow it, too, of a part of an object that holds none, up to its end.
  bool allow_zero_memset_of_parts = false;
  // Allow `cond ? a : b` where both arms have the same tracked pointer type.
  bool allow_same_type_ternary = false;
  // Allow `offsetof(T, m)` on tracked records.
  bool allow_offsetof = true;
  // Allow non-canonical `StmtExpr` of tracked type when all inner statements
  // are individually checked by the gate.
  bool allow_checked_stmt_expr = false;
  // Allow `&x->field` for non-tracked fields when unconverted and unoffset.
  bool allow_unconverted_field_addr = true;
  // Allow passing an unconverted, unoffset `&x->non_tracked_field` to an
  // external call whose parameter is a typed non-void pointer (never byte-copy
  // calls).
  bool allow_typed_field_addr_ext_calls = false;
  // Allow `_printk` calls taking a tracked pointer (for bitmask of roots).
  uint32_t allow_printk_roots = 0;

  // Optional per-statement domain hook invoked for every statement in every
  // function. Return a non-empty reason to refuse `f`.
  std::optional<absl::FunctionRef<std::string(const clang::Stmt *absl_nonnull,
                                              const FuseFunction &)>>
      check_domain_stmt = std::nullopt;
};

struct SyntaxGateResult {
  // Refusals formatted as `WHERE: REASON`, sorted.
  absl::btree_set<std::string> refusals = {};
  // Verified opaque slot reads: slot -> set of target record names.
  absl::btree_map<std::string, absl::btree_set<std::string>> opaque_reads = {};
  // Recorded opaque slot stores across `fs/fuse`.
  std::vector<OpaqueStoreRecord> opaque_stores = {};
  // The calls of PTR_ERR that would give an object on, were they given one.
  absl::flat_hash_set<const clang::CallExpr *> error_calls = {};
};

// Runs the refuse-by-default syntax gate over every file-scope global variable
// and every function in `prog`.
SyntaxGateResult RunSyntaxGate(const FuseProgram &prog,
                               const TrackedTypes &types,
                               const SyntaxGateConfig &config);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_SYNTAX_GATE_H_

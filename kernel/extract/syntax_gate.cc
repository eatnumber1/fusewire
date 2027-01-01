// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/syntax_gate.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/SourceLocation.h"
#include "clang/Basic/SourceManager.h"
#include "kernel/extract/cfg_worklist.h"
#include "kernel/extract/kernel_functions.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "llvm/ADT/FoldingSet.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::BinaryOperator;
using clang::CallExpr;
using clang::CastExpr;
using clang::ConditionalOperator;
using clang::Decl;
using clang::DeclRefExpr;
using clang::DeclStmt;
using clang::DoStmt;
using clang::Expr;
using clang::FieldDecl;
using clang::FunctionDecl;
using clang::GCCAsmStmt;
using clang::InitListExpr;
using clang::MemberExpr;
using clang::ParmVarDecl;
using clang::QualType;
using clang::RecordDecl;
using clang::ReturnStmt;
using clang::Stmt;
using clang::StmtExpr;
using clang::UnaryOperator;
using clang::VarDecl;

using ParentMap = absl::flat_hash_map<const Stmt *, const Stmt *>;

// Where fs/iomap's functions are declared: they give a `void *` that they are
// given back to fs/fuse, by a slot.
constexpr std::string_view kIomapHeader = "include/linux/iomap.h";
constexpr std::string_view kFilePrivateData = "file.private_data";
constexpr std::string_view kCbParamPrefix = "cb_param:";
// C11 7.24.6.1: memset(dest, ch, count) takes three arguments.
constexpr unsigned kMemsetMinArgs = 3;
// include/linux/slab.h: kmalloc(size, flags) takes two arguments.
constexpr unsigned kAllocMinArgs = 2;
// include/linux/slab.h: kcalloc(n, size, flags) takes three arguments.
constexpr unsigned kKcallocMinArgs = 3;

bool IsErrPtrHelper(std::string_view name) {
  constexpr std::array<std::string_view, 6> kErr = {
      "IS_ERR",  "PTR_ERR",         "PTR_ERR_OR_ZERO",
      "ERR_PTR", "IS_ERR_OR_NULL", "ERR_CAST"};
  return absl::c_linear_search(kErr, name);
}

bool IsFreeHelper(std::string_view name) {
  return name == "kfree" || name == "kmem_cache_free";
}

// `:LINE` and the source text of `s`: what a refusal is for.
std::string LocationAndNodeSource(const Stmt *absl_nonnull s,
                                  const ASTContext &ctx) {
  return absl::StrCat(LocationText(s, ctx), " ", SourceText(*s, ctx));
}

class RecordCollector final : public WholeTreeVisitor {
 public:
  void RecordTypeDef(QualType t) {
    QualType u = UnwrapType(t);
    const RecordDecl *r = u.isNull() ? nullptr : u->getAsRecordDecl();
    const RecordDecl *def = r == nullptr ? nullptr : r->getDefinition();
    if (def != nullptr && seen_.insert(def).second) {
      records.push_back(def);
    }
  }
  bool VisitRecordDecl(const RecordDecl *absl_nonnull r) override {
    const RecordDecl *def = r->getDefinition();
    if (def != nullptr && seen_.insert(def).second) {
      records.push_back(def);
    }
    return true;
  }
  bool VisitExpr(const Expr *absl_nonnull e) override {
    RecordTypeDef(e->getType());
    return true;
  }
  bool VisitVarDecl(const VarDecl *absl_nonnull v) override {
    RecordTypeDef(v->getType());
    return true;
  }
  std::vector<const RecordDecl *> records;

 private:
  absl::flat_hash_set<const RecordDecl *> seen_;
};

QualType PeelValueWrappers(QualType t) {
  for (;;) {
    t = t.getCanonicalType().getUnqualifiedType();
    if (const auto *at = llvm::dyn_cast<clang::ArrayType>(t.getTypePtr())) {
      t = at->getElementType();
    } else if (const auto *atom =
                   llvm::dyn_cast<clang::AtomicType>(t.getTypePtr())) {
      t = atom->getValueType();
    } else {
      return t;
    }
  }
}

using RecordInfoMap = absl::flat_hash_map<std::string, TrackedTypeInfo>;

TrackedTypeInfo LookupRecord(const RecordInfoMap &records,
                             const RecordDecl *absl_nullable r) {
  if (r == nullptr) {
    return {};
  }
  const RecordDecl &ref = *r;
  auto it = records.find(RecordKey(&ref));
  return it == records.end() ? TrackedTypeInfo{} : it->second;
}

bool FnPtrTouchesCbRoot(const clang::FunctionProtoType *absl_nonnull ft,
                        uint32_t cb_root_mask, const RecordInfoMap &records) {
  auto hits = [&](QualType qt) {
    return (LookupRecord(records, UnwrapType(qt)->getAsRecordDecl()).mask() &
            cb_root_mask) != 0;
  };
  return hits(ft->getReturnType()) || absl::c_any_of(ft->getParamTypes(), hits);
}

void PropagatePtrField(const RecordDecl *absl_nonnull owner, QualType v,
                       std::span<const RootTypeSpec> roots,
                       uint32_t ptr_root_mask, uint32_t cb_root_mask,
                       const RecordInfoMap &records, TrackedTypeInfo &dst) {
  QualType pt = v->getPointeeType().getCanonicalType();
  if (const auto *ft = pt->getAs<clang::FunctionProtoType>();
      ft != nullptr && cb_root_mask != 0 && dst.val_mask == 0 &&
      FnPtrTouchesCbRoot(ft, cb_root_mask, records)) {
    dst.has_cb_table = true;
  }
  TrackedTypeInfo sub =
      LookupRecord(records, UnwrapType(v)->getAsRecordDecl());
  uint32_t cand = sub.mask() & ptr_root_mask;
  std::string_view owner_name = owner->getName();
  for (size_t i = 0; i < roots.size(); ++i) {
    uint32_t bit = uint32_t{1} << static_cast<unsigned>(i);
    if ((cand & bit) != 0 && !roots[i].no_ptr_from.contains(owner_name)) {
      dst.ptr_mask |= bit;
    }
  }
}

bool PropagateField(const RecordDecl *absl_nonnull owner,
                    const FieldDecl *absl_nonnull f,
                    std::span<const RootTypeSpec> roots, uint32_t ptr_root_mask,
                    uint32_t cb_root_mask, const RecordInfoMap &records,
                    TrackedTypeInfo &dst) {
  TrackedTypeInfo before = dst;
  QualType v = PeelValueWrappers(f->getType());
  if (const RecordDecl *vr = v->getAsRecordDecl()) {
    TrackedTypeInfo sub = LookupRecord(records, vr);
    dst.val_mask |= sub.val_mask;
    dst.ptr_mask |= sub.ptr_mask;
    dst.has_cb_table |= sub.has_cb_table;
  } else if (v->isPointerType()) {
    PropagatePtrField(owner, v, roots, ptr_root_mask, cb_root_mask, records,
                      dst);
  }
  return dst.val_mask != before.val_mask || dst.ptr_mask != before.ptr_mask ||
         dst.has_cb_table != before.has_cb_table;
}

void SeedRootMasks(std::span<const RecordDecl *const> all_records,
                   std::span<const RootTypeSpec> roots,
                   RecordInfoMap &records) {
  for (const RecordDecl *r : all_records) {
    TrackedTypeInfo &info = records[RecordKey(r)];
    for (size_t i = 0; i < roots.size(); ++i) {
      if (r->getName() == roots[i].name) {
        info.val_mask |= uint32_t{1} << static_cast<unsigned>(i);
      }
    }
  }
}

void CloseTrackedRecords(std::span<const RecordDecl *const> all_records,
                         std::span<const RootTypeSpec> roots,
                         uint32_t ptr_root_mask, uint32_t cb_root_mask,
                         RecordInfoMap &records) {
  bool changed = true;
  while (changed) {
    changed = false;
    for (const RecordDecl *r : all_records) {
      TrackedTypeInfo &info = records[RecordKey(r)];
      for (const FieldDecl *f : r->fields()) {
        changed |= PropagateField(r, f, roots, ptr_root_mask, cb_root_mask,
                                  records, info);
      }
    }
  }
}

// `e` past parentheses and the casts that keep a pointer's value. One through
// an integer may cut it.
const Expr *absl_nonnull StripPointerCasts(const Expr *absl_nonnull e) {
  for (;;) {
    e = e->IgnoreParens();
    const auto *c = llvm::dyn_cast<CastExpr>(e);
    if (c == nullptr || (c->getCastKind() != clang::CK_NoOp &&
                         c->getCastKind() != clang::CK_BitCast &&
                         c->getCastKind() != clang::CK_LValueToRValue)) {
      return e;
    }
    e = c->getSubExpr();
  }
}

const Expr *absl_nonnull ExtractMptrSrc(const StmtExpr *absl_nonnull se,
                                        const Expr *absl_nonnull lhs) {
  const Expr *u = StripPointerCasts(lhs);
  const VarDecl *var = NamedVariable(u);
  if (var != nullptr && var->hasInit()) {
    bool in_se = absl::c_any_of(
        se->getSubStmt()->body(), [&](const Stmt *absl_nonnull st) {
          const auto *ds = llvm::dyn_cast<DeclStmt>(st);
          return ds != nullptr &&
                 absl::c_linear_search(ds->decls(),
                                       static_cast<const Decl *>(var));
        });
    if (in_se) {
      return StripPointerCasts(var->getInit());
    }
  }
  return u;
}

bool IsConstCbTableAssign(const BinaryOperator *absl_nonnull assign) {
  if (!assign->getLHS()->getType()->getPointeeType().isConstQualified()) {
    return false;
  }
  const Expr *rhs = assign->getRHS()->IgnoreParenCasts();
  const Expr *addr = AddressedBy(rhs);
  const VarDecl *v = NamedVariable(addr != nullptr ? addr : rhs);
  if (v == nullptr) {
    return false;
  }
  QualType qt =
      addr != nullptr ? v->getType() : v->getType()->getPointeeType();
  return qt.isConstQualified() && (addr == nullptr || v->hasGlobalStorage());
}

// The rules that an idiom excuses one of its nodes from. The node still meets
// every other rule, and its children all of them.
enum class ExcuseRule {
  // The cast to `void *` that container_of makes of the pointer it is given, or
  // one of an address past an object (kAddressPast).
  kTrackedToVoid,
  // `p + N` of a tracked object, for the memory after it that was allocated
  // with it: a store of its address in a field for something else.
  kAddressPast,
  // The outer cast of container_of, from `void *` to the object around the
  // member: CanonicalContainerOf has checked that the object fits.
  kVoidToTracked,
  // The address of file.private_data that READ_ONCE and WRITE_ONCE go through.
  // What the slot holds is checked by the typed cast of the READ_ONCE
  // (opaque_reads) and by the store that is recorded for the WRITE_ONCE.
  kOpaqueAddr,
  // The names of file.private_data in READ_ONCE's typeof and sizeof, which are
  // not evaluated. Its value is checked where it is used.
  kOpaqueRaw,
  // The address of an rb_node that RB_CLEAR_NODE and RB_EMPTY_NODE compare
  // with, or store in, that same node.
  kMemberAddrCast,
  // An address of a part of a tracked object that container_of takes: the type
  // and the offset of the object are asked for.
  kPartAddress,
  // The cast of WRITE_ONCE(x->ops, &const_table) that adds volatile.
  kVolatileCast,
  // The statement expression that an idiom is.
  kStatementExpr,
};

bool IsErrorAttrCall(const CallExpr *absl_nonnull call) {
  const FunctionDecl *cf = call->getDirectCallee();
  return cf != nullptr && call->getNumArgs() == 0 &&
         cf->hasAttr<clang::ErrorAttr>();
}

bool IsPureBuiltinName(std::string_view name) {
  constexpr std::array<std::string_view, 8> kPureBuiltins = {
      "__builtin_expect",
      "__builtin_expect_with_probability",
      "__builtin_constant_p",
      "__builtin_types_compatible_p",
      "__builtin_classify_type",
      "__builtin_object_size",
      "__builtin_dynamic_object_size",
      "__builtin_assume_aligned",
  };
  return absl::c_linear_search(kPureBuiltins, name);
}

bool IsPureBuiltinCall(const CallExpr *absl_nonnull call) {
  const FunctionDecl *cf = call->getDirectCallee();
  return cf != nullptr && cf->getBuiltinID() != 0 &&
         IsPureBuiltinName(NameOf(cf));
}

// `compiletime_assert` is `if (0) error_fn();` (often inside `do { } while (0)`).
bool IsGuardedCompiletimeAssert(const Stmt *absl_nonnull root,
                                const CallExpr *absl_nonnull call,
                                const ASTContext &ctx) {
  if (!IsErrorAttrCall(call)) {
    return false;
  }
  Statements st;
  st.TraverseStmt(const_cast<Stmt *>(root));
  return absl::c_any_of(st.all, [&](const Stmt *absl_nonnull s) {
    const auto *ifs = llvm::dyn_cast<clang::IfStmt>(s);
    if (ifs == nullptr || ConstantOf(ifs->getCond(), ctx) != 0) {
      return false;
    }
    Statements inner;
    inner.TraverseStmt(const_cast<Stmt *>(ifs->getThen()));
    return absl::c_linear_search(inner.all, static_cast<const Stmt *>(call));
  });
}

// fs/fuse/dev.c:fuse_request_find passes `&fpq->processing[hash]` to
// list_for_each_entry. The subscript base decays to `struct list_head *`.
bool IsListHeadSubscript(const clang::ArraySubscriptExpr *absl_nonnull sub) {
  const Expr *base = sub->getBase();
  return llvm::isa<MemberExpr, DeclRefExpr>(base->IgnoreParenImpCasts()) &&
         IsRecord(base->getType(), "list_head");
}

bool HasDisallowedSubscript(const Stmt *absl_nonnull root) {
  Statements st;
  st.TraverseStmt(const_cast<Stmt *>(root));
  return absl::c_any_of(st.all, [](const Stmt *absl_nonnull s) {
    const auto *sub = llvm::dyn_cast<clang::ArraySubscriptExpr>(s);
    return sub != nullptr && !IsListHeadSubscript(sub);
  });
}

bool IsAllocTagStatic(const VarDecl *absl_nonnull vd,
                      const TrackedTypes &types) {
  return !types.IsTracked(vd->getType()) &&
         (IsRecord(vd->getType(), "alloc_tag") ||
          IsRecord(vd->getType(), "alloc_tag_counters"));
}

bool HasDisallowedAllocDecl(const Stmt *absl_nonnull root,
                            const TrackedTypes &types) {
  Statements st;
  st.TraverseStmt(const_cast<Stmt *>(root));
  return absl::c_any_of(st.all, [&](const Stmt *absl_nonnull s) {
    const auto *ds = llvm::dyn_cast<DeclStmt>(s);
    if (ds == nullptr) {
      return false;
    }
    return absl::c_any_of(ds->decls(), [&](const Decl *absl_nonnull d) {
      const auto *vd = llvm::dyn_cast<VarDecl>(d);
      if (vd == nullptr) {
        return false;
      }
      if (vd->hasAttr<clang::CleanupAttr>()) {
        return true;
      }
      return vd->hasGlobalStorage() && !IsAllocTagStatic(vd, types);
    });
  });
}

bool IsAllocHelperCall(const CallExpr *absl_nonnull call,
                       const FuseProgram &prog) {
  const FunctionDecl *cf = call->getDirectCallee();
  if (cf == nullptr) {
    return false;
  }
  if (cf->getBuiltinID() != 0) {
    return IsPureBuiltinCall(call);
  }
  if (prog.Ours(cf) != nullptr || !prog.IsKnown(*cf)) {
    return false;
  }
  std::string_view n = NameOf(cf);
  return n == "mem_alloc_profiling_enabled" || n == "alloc_tag_save" ||
         n == "alloc_tag_restore" || n == "size_mul" || n == "size_add";
}

// Whether `s` alone does nothing but give a value or hold other statements. A
// jump, a loop that may run twice, assembly and an atomic are not on the list.
bool IsEffectFreeKind(const Stmt *absl_nonnull s) {
  if (const auto *ds = llvm::dyn_cast<DeclStmt>(s)) {
    return absl::c_none_of(VarDeclsOf(ds), [](const VarDecl *absl_nonnull v) {
      return v->hasAttr<clang::CleanupAttr>();
    });
  }
  return llvm::isa<
      clang::ParenExpr, CastExpr, DeclRefExpr, MemberExpr,
      clang::ArraySubscriptExpr, clang::IntegerLiteral,
      clang::CharacterLiteral, clang::StringLiteral, clang::PredefinedExpr,
      clang::ConstantExpr, clang::UnaryExprOrTypeTraitExpr, clang::TypeTraitExpr,
      clang::OffsetOfExpr, InitListExpr, clang::ImplicitValueInitExpr,
      clang::DesignatedInitExpr, clang::CompoundLiteralExpr,
      ConditionalOperator, clang::GenericSelectionExpr, StmtExpr, UnaryOperator,
      BinaryOperator, CallExpr, clang::CompoundStmt, clang::IfStmt, DoStmt,
      clang::NullStmt>(s);
}

// The first node of `root` that is not the idiom's own operation and does
// something: a client takes the idiom for one value, and would miss it. Null
// for none.
const Stmt *absl_nullable ForeignEffectIn(
    const Stmt *absl_nonnull root, const ASTContext &ctx,
    const absl::flat_hash_set<const Stmt *> &own_ops,
    absl::FunctionRef<bool(const CallExpr *absl_nonnull)> own_call) {
  Statements st;
  st.TraverseStmt(const_cast<Stmt *>(root));
  for (const Stmt *s : st.all) {
    if (own_ops.contains(s)) {
      continue;
    }
    const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
    const auto *u = llvm::dyn_cast<UnaryOperator>(s);
    const auto *call = llvm::dyn_cast<CallExpr>(s);
    if (!IsEffectFreeKind(s) || (bin != nullptr && bin->isAssignmentOp()) ||
        (u != nullptr && u->isIncrementDecrementOp()) ||
        (call != nullptr && !own_call(call) && !IsPureBuiltinCall(call) &&
         !IsGuardedCompiletimeAssert(root, call, ctx))) {
      return s;
    }
  }
  return nullptr;
}

bool IdiomHasForeignEffect(
    const Stmt *absl_nonnull root, const ASTContext &ctx,
    const absl::flat_hash_set<const Stmt *> &own_ops,
    absl::FunctionRef<bool(const CallExpr *absl_nonnull)> own_call) {
  return ForeignEffectIn(root, ctx, own_ops, own_call) != nullptr;
}

bool NoOwnCall(const CallExpr *absl_nonnull) { return false; }

// Peels only ParenExpr and no-op casts (never bitcasts or arithmetic).
const Expr *absl_nonnull StripParenNoOp(const Expr *absl_nonnull e) {
  for (;;) {
    while (const auto *p = llvm::dyn_cast<clang::ParenExpr>(e)) {
      e = p->getSubExpr();
    }
    const auto *c = llvm::dyn_cast<CastExpr>(e);
    if (c == nullptr || (c->getCastKind() != clang::CK_NoOp &&
                         c->getCastKind() != clang::CK_LValueToRValue)) {
      return e;
    }
    e = c->getSubExpr();
  }
}

// `*(volatile T *)&x->slot`, what READ_ONCE and WRITE_ONCE access a slot by.
struct VolatileAccess {
  const UnaryOperator *absl_nonnull deref;
  const CastExpr *absl_nonnull cast;
  const UnaryOperator *absl_nonnull addr;
  const MemberExpr *absl_nonnull slot;
};

// Skips no arithmetic and no cast to another type.
std::optional<VolatileAccess> MatchVolatileMemberDeref(
    const Expr *absl_nonnull e, bool require_void_ptr) {
  const auto *deref = llvm::dyn_cast<UnaryOperator>(StripParenNoOp(e));
  if (deref == nullptr || deref->getOpcode() != clang::UO_Deref) {
    return std::nullopt;
  }
  const auto *cast = llvm::dyn_cast<CastExpr>(deref->getSubExpr()->IgnoreParens());
  if (cast == nullptr ||
      !cast->getType()->getPointeeType().isVolatileQualified()) {
    return std::nullopt;
  }
  const auto *addr =
      llvm::dyn_cast<UnaryOperator>(StripParenNoOp(cast->getSubExpr()));
  if (addr == nullptr || addr->getOpcode() != clang::UO_AddrOf) {
    return std::nullopt;
  }
  const MemberExpr *m = MemberOf(addr->getSubExpr()->IgnoreParens());
  if (m == nullptr) {
    return std::nullopt;
  }
  QualType pt =
      cast->getType()->getPointeeType().getCanonicalType().getUnqualifiedType();
  QualType mt = m->getType().getCanonicalType().getUnqualifiedType();
  if (pt != mt || (require_void_ptr && !IsVoidPtrType(mt))) {
    return std::nullopt;
  }
  return VolatileAccess{.deref = deref, .cast = cast, .addr = addr, .slot = m};
}

std::optional<VolatileAccess> MatchReadOnceMember(
    const StmtExpr *absl_nonnull se, const ASTContext &ctx,
    bool require_void_ptr) {
  const Expr *last = LastOf(se);
  if (last == nullptr) {
    return std::nullopt;
  }
  std::optional<VolatileAccess> access =
      MatchVolatileMemberDeref(last, require_void_ptr);
  if (!access.has_value() || IdiomHasForeignEffect(se, ctx, {}, NoOwnCall)) {
    return std::nullopt;
  }
  return access;
}

bool IsSameExpr(const Expr *absl_nonnull a, const Expr *absl_nonnull b,
                const ASTContext &ctx) {
  llvm::FoldingSetNodeID ia;
  llvm::FoldingSetNodeID ib;
  a->Profile(ia, ctx, /*Canonical=*/true);
  b->Profile(ib, ctx, /*Canonical=*/true);
  return ia == ib;
}

// Whether the value of `e` is dropped: it is a statement of a block, and not
// the one that gives a statement expression its value.
bool IsValueUnused(const Expr *absl_nonnull e, const ParentMap &parent) {
  const auto *block =
      llvm::dyn_cast<clang::CompoundStmt>(ParentPast(e, parent));
  if (block == nullptr) {
    return false;
  }
  const auto *around = llvm::dyn_cast<StmtExpr>(ParentPast(block, parent));
  const Expr *last = around == nullptr ? nullptr : LastOf(around);
  return last == nullptr || last->IgnoreParens() != e;
}

// Linux `RB_CLEAR_NODE(&x->f)` / `RB_EMPTY_NODE(&x->f)`:
// `(&x->f)->__rb_parent_color =/== (unsigned long)(&x->f)`. Gives the address
// on the right, which is cast to a number; null when it is not of the very
// member on the left, or when an assignment gives that number on.
const UnaryOperator *absl_nullable MatchRbNodeSelfOp(
    const BinaryOperator *absl_nonnull bin, const ASTContext &ctx,
    const ParentMap &parent) {
  bool clears = bin->getOpcode() == clang::BO_Assign;
  if (!clears && bin->getOpcode() != clang::BO_EQ &&
      bin->getOpcode() != clang::BO_NE) {
    return nullptr;
  }
  const MemberExpr *lhs = MemberOf(bin->getLHS()->IgnoreParenImpCasts());
  if (lhs == nullptr ||
      NameOfField(FieldOf(lhs)) != "rb_node.__rb_parent_color") {
    return nullptr;
  }
  const auto *left = llvm::dyn_cast<UnaryOperator>(
      lhs->getBase()->IgnoreParenImpCasts());
  const auto *right =
      llvm::dyn_cast<UnaryOperator>(bin->getRHS()->IgnoreParenCasts());
  if (left == nullptr || right == nullptr ||
      right->getOpcode() != clang::UO_AddrOf ||
      MemberOf(right->getSubExpr()->IgnoreParens()) == nullptr ||
      !IsSameExpr(left, right, ctx) || (clears && !IsValueUnused(bin, parent)) ||
      IdiomHasForeignEffect(bin, ctx, {bin}, NoOwnCall)) {
    return nullptr;
  }
  return right;
}

// Matches Linux `fd_file(f)`: `(struct file *)((f).word & ~flags)`.
bool IsLinuxFdFileCast(const CastExpr *absl_nonnull cast) {
  if (!IsRecord(cast->getType()->getPointeeType(), "file")) {
    return false;
  }
  const auto *bin =
      llvm::dyn_cast<BinaryOperator>(cast->getSubExpr()->IgnoreParenCasts());
  if (bin == nullptr || bin->getOpcode() != clang::BO_And) {
    return false;
  }
  const MemberExpr *m = MemberOf(bin->getLHS()->IgnoreParenCasts());
  return m != nullptr && NameOfField(FieldOf(m)) == "fd.word";
}

// Linux `WRITE_ONCE(x->slot, val)` of a `void *` field, with one assignment and
// `while (0)`. What else is in it is for the caller to look at.
struct WriteOnce {
  const BinaryOperator *absl_nonnull store;
  VolatileAccess to;
};

std::optional<WriteOnce> MatchWriteOnceVoidField(const DoStmt *absl_nonnull ds,
                                                 const ASTContext &ctx) {
  if (ConstantOf(ds->getCond(), ctx) != 0) {
    return std::nullopt;
  }
  Statements st;
  st.TraverseStmt(const_cast<DoStmt *>(ds));
  std::optional<WriteOnce> found;
  for (const Stmt *s : st.all) {
    const auto *b = llvm::dyn_cast<BinaryOperator>(s);
    if (b == nullptr || !b->isAssignmentOp()) {
      continue;
    }
    if (found.has_value() || b->getOpcode() != clang::BO_Assign) {
      return std::nullopt;
    }
    std::optional<VolatileAccess> to =
        MatchVolatileMemberDeref(b->getLHS(), /*require_void_ptr=*/true);
    if (!to.has_value()) {
      return std::nullopt;
    }
    found = WriteOnce{.store = b, .to = *to};
  }
  return found;
}

bool IsFlOwnerTypedef(QualType t) {
  if (const auto *td = llvm::dyn_cast<clang::TypedefType>(t.getTypePtr())) {
    return std::string_view(td->getDecl()->getName()) == "fl_owner_t";
  }
  return false;
}

const Stmt *absl_nonnull ParentPastImpl(const Stmt *absl_nonnull s,
                                        const ParentMap &parent,
                                        bool skip_all_imp_casts) {
  const Stmt *cur = s;
  for (auto it = parent.find(cur); it != parent.end(); it = parent.find(cur)) {
    const Stmt *p = it->second;
    if (llvm::isa<clang::ParenExpr>(p)) {
      cur = p;
      continue;
    }
    if (const auto *ic = llvm::dyn_cast<clang::ImplicitCastExpr>(p);
        ic != nullptr &&
        (skip_all_imp_casts ||
         ic->getCastKind() == clang::CK_LValueToRValue)) {
      cur = p;
      continue;
    }
    return p;
  }
  return cur;
}

const Stmt *absl_nonnull ParentPastL2R(const Stmt *absl_nonnull s,
                                       const ParentMap &parent) {
  return ParentPastImpl(s, parent, /*skip_all_imp_casts=*/false);
}

// An address of a part of a tracked object, as an expression has it.
struct PartAddress {
  // The member of the tracked object that the part is in; empty for none.
  std::string member = {};
  // What names the part where that is not the member itself.
  const Expr *absl_nullable by = nullptr;
  // It is of an element of an array, of which it may go to another.
  bool in_array = false;
};

// `e` where an array decays to it: the array.
const Expr *absl_nullable DecayedArray(const Expr *absl_nonnull e) {
  const auto *decay = llvm::dyn_cast<clang::ImplicitCastExpr>(e->IgnoreParens());
  return decay != nullptr &&
                 decay->getCastKind() == clang::CK_ArrayToPointerDecay
             ? decay->getSubExpr()
             : nullptr;
}

// Where a value goes: past what gives it on as it is, to who uses it.
struct ValueUse {
  const Stmt *absl_nonnull at;     // who uses it
  const Expr *absl_nonnull value;  // the last expression that gave it on
};

// The field that a value is stored in, by an assignment or by its name as an
// object is made.
const FieldDecl *absl_nullable FieldGiven(const ValueUse &use) {
  if (const auto *made = llvm::dyn_cast<clang::DesignatedInitExpr>(use.at)) {
    const auto *last = made->getDesignator(made->size() - 1);
    return last->isFieldDesignator() ? last->getFieldDecl() : nullptr;
  }
  const auto *bin = llvm::dyn_cast<BinaryOperator>(use.at);
  const MemberExpr *to = bin != nullptr && bin->getRHS() == use.value
                             ? MemberOf(bin->getLHS()->IgnoreParens())
                             : nullptr;
  return to != nullptr && bin->getOpcode() == clang::BO_Assign ? FieldOf(to)
                                                               : nullptr;
}

// The functions of fs/fuse that `call` may call: for a call through a field of
// its own, each that has the type.
std::vector<const FuseFunction *> MayCall(const CallExpr *absl_nonnull call,
                                          const FuseProgram &prog) {
  if (const FunctionDecl *callee = call->getDirectCallee()) {
    const FuseFunction *ours = prog.Ours(callee);
    return ours == nullptr ? std::vector<const FuseFunction *>{}
                           : std::vector<const FuseFunction *>{ours};
  }
  const MemberExpr *through = MemberOf(call->getCallee()->IgnoreParenImpCasts());
  std::vector<const FuseFunction *> called;
  if (through == nullptr ||
      !prog.FileOf(FieldOf(through)).starts_with("fs/fuse/")) {
    return called;
  }
  // By its text, since each file has types of its own.
  std::string type =
      through->getType()->getPointeeType().getCanonicalType().getAsString();
  for (const auto &f : prog.functions()) {
    if (f->decl->getType().getCanonicalType().getAsString() == type) {
      called.push_back(f.get());
    }
  }
  return called;
}

// The variables that `ds` initialises with the value of `use`.
std::vector<const VarDecl *> VariablesDeclared(
    const ValueUse &use, const DeclStmt *absl_nonnull ds) {
  std::vector<const VarDecl *> to;
  for (const VarDecl *vd : VarDeclsOf(ds)) {
    if (vd->getInit() == use.value) {
      to.push_back(vd);
    }
  }
  return to;
}

// The variable that `bin` assigns the value of `use` to; empty for none.
std::vector<const VarDecl *> VariablesAssigned(
    const ValueUse &use, const BinaryOperator *absl_nonnull bin) {
  const VarDecl *vd =
      bin->getOpcode() == clang::BO_Assign && bin->getRHS() == use.value
          ? NamedVariable(bin->getLHS())
          : nullptr;
  if (vd == nullptr) {
    return {};
  }
  return {vd};
}

// The parameters of fs/fuse's own that `call` passes the value of `use` to.
std::vector<const VarDecl *> ParametersPassed(
    const ValueUse &use, const CallExpr *absl_nonnull call,
    const FuseProgram &prog) {
  std::vector<const VarDecl *> to;
  for (const FuseFunction *callee : MayCall(call, prog)) {
    for (unsigned i = 0; i < callee->decl->getNumParams(); ++i) {
      if (call->getArg(i) == use.value) {
        to.push_back(callee->decl->getParamDecl(i));
      }
    }
  }
  return to;
}

// The variables and the parameters of fs/fuse's own that a value goes to.
std::vector<const VarDecl *> VariablesGiven(const ValueUse &use,
                                            const FuseProgram &prog) {
  if (const auto *ds = llvm::dyn_cast<DeclStmt>(use.at)) {
    return VariablesDeclared(use, ds);
  }
  if (const auto *bin = llvm::dyn_cast<BinaryOperator>(use.at)) {
    return VariablesAssigned(use, bin);
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(use.at)) {
    return ParametersPassed(use, call, prog);
  }
  return {};
}

// Where a field is in its struct, how large it is and whether it is a pointer.
struct FieldPlace {
  int64_t offset;
  int64_t size;
  bool is_pointer;
  bool operator==(const FieldPlace &) const = default;
};

// Whether a pointer to a `from` may be used as one to a `to`: structs whose
// fields have the same places and sizes, as fuse_in_arg and fuse_arg.
bool HaveOneLayout(QualType from, QualType to) {
  const RecordDecl *a = from->getAsRecordDecl();
  const RecordDecl *b = to->getAsRecordDecl();
  if (a == nullptr || b == nullptr || a->isUnion() || b->isUnion()) {
    return false;
  }
  auto places = [&](const RecordDecl *absl_nonnull r) {
    std::vector<FieldPlace> each;
    for (const FieldDecl *field : r->fields()) {
      each.push_back({.offset = OffsetOf(field),
                      .size = static_cast<int64_t>(
                          r->getASTContext().getTypeSize(field->getType())),
                      .is_pointer = field->getType()->isPointerType()});
    }
    return each;
  };
  return places(a) == places(b);
}

// Whether `cast` gives its operand on as it is.
bool CastGivesOn(const CastExpr *absl_nonnull cast) {
  bool as_it_is =
      cast->getCastKind() == clang::CK_BitCast &&
      (IsVoidPtrType(cast->getType()) ||
       HaveOneLayout(cast->getSubExpr()->getType()->getPointeeType(),
                     cast->getType()->getPointeeType()));
  return as_it_is || cast->getCastKind() == clang::CK_NoOp ||
         cast->getCastKind() == clang::CK_LValueToRValue;
}

// The statement expression that has the value of `value`, the last statement of
// its body `block`; null where `block` is no such body or ends otherwise.
const StmtExpr *absl_nullable StmtExprEndedBy(
    const clang::CompoundStmt *absl_nonnull block,
    const Expr *absl_nonnull value, const ParentMap &parent) {
  auto around = parent.find(block);
  const auto *se = around == parent.end()
                       ? nullptr
                       : llvm::dyn_cast<StmtExpr>(around->second);
  return se == nullptr || LastOf(se) != value ? nullptr : se;
}

// The expression that gives `value` on as it is, where `user`, its parent, is
// or ends one; null where `user` does something else with it.
const Expr *absl_nullable GivenOn(const Expr *absl_nonnull value,
                                  const Stmt *absl_nonnull user,
                                  const ParentMap &parent) {
  if (const auto *cast = llvm::dyn_cast<CastExpr>(user)) {
    return CastGivesOn(cast) ? cast : nullptr;
  }
  if (const auto *cond = llvm::dyn_cast<ConditionalOperator>(user)) {
    return cond->getCond() == value ? nullptr : cond;
  }
  if (const auto *bin = llvm::dyn_cast<BinaryOperator>(user)) {
    bool gives =
        bin->getOpcode() == clang::BO_Comma && bin->getRHS() == value;
    return gives ? bin : nullptr;
  }
  if (const auto *block = llvm::dyn_cast<clang::CompoundStmt>(user)) {
    return StmtExprEndedBy(block, value, parent);
  }
  return llvm::dyn_cast<clang::ParenExpr>(user);
}

ValueUse UseOf(const Expr *absl_nonnull e, const ParentMap &parent) {
  ValueUse use = {.at = e, .value = e};
  for (;;) {
    auto it = parent.find(use.value);
    if (it == parent.end()) {
      // The whole of what a global is initialised with.
      use.at = use.value;
      return use;
    }
    use.at = it->second;
    const Expr *on = GivenOn(use.value, use.at, parent);
    if (on == nullptr) {
      return use;
    }
    use.value = on;
  }
}

struct RawOpaqueRead {
  std::string where;
  const FuseFunction *absl_nonnull fn;
  std::string slot;
  // As a type that is not tracked: right where nothing tracked is in the slot.
  bool as_other = false;
  std::string reason;
};

// The `p + N` that `cast` makes a `void *` of, to store it in a field for no
// tracked object; null where it does not.
const BinaryOperator *absl_nullable AddressPast(const CastExpr *absl_nonnull cast,
                                                const ParentMap &parent,
                                                const ASTContext &ctx) {
  const auto *past =
      llvm::dyn_cast<BinaryOperator>(cast->getSubExpr()->IgnoreParens());
  const auto *store = llvm::dyn_cast<BinaryOperator>(ParentPast(cast, parent));
  return IsVoidPtrType(cast->getType()) && past != nullptr &&
                 past->getOpcode() == clang::BO_Add && store != nullptr &&
                 store->getOpcode() == clang::BO_Assign &&
                 ConstantOf(past->getRHS(), ctx).value_or(0) >= 1
             ? past
             : nullptr;
}

class GateRunner {
 public:
  GateRunner(const FuseProgram &prog, const TrackedTypes &types,
             const SyntaxGateConfig &config)
      : prog_(prog), types_(types), config_(config) {}

  SyntaxGateResult Run() {
    for (const auto &fp : prog_.functions()) {
      ParentCollector parents;
      parents.TraverseStmt(const_cast<Stmt *>(fp->decl->getBody()));
      parents_[fp.get()] = std::move(parents.parent);
      CollectContainersOfParts(*fp);
    }
    FindSizedParameters();
    FollowParts();
    CheckGlobals();
    for (const auto &fp : prog_.functions()) {
      if (prog_.IsImpostor(*fp->decl)) {
        Refuse(fp->where, "has the name of a function of kernel_functions.cc");
      }
      CheckFunction(*fp);
    }
    CheckOpaqueSlots();
    CheckVoidPtrPtrTargets();
    CheckFlOwnerOpaqueUse();
    return std::move(res_);
  }

 private:
  struct CheckContext {
    std::string_view where;
    const ASTContext &ctx;
    const FuseFunction *absl_nullable fn = nullptr;
    bool in_cb_table_init = false;
  };

  void Refuse(std::string_view where, std::string_view reason) {
    res_.refusals.insert(absl::StrCat(where, ": ", reason));
  }

  bool IsSensitiveFn(const FunctionDecl *absl_nullable fn) const {
    const FuseFunction *ff = prog_.Ours(fn);
    return ff != nullptr && config_.sensitive_fns.contains(ff);
  }

  bool IsOpaqueSlotField(std::string_view field, QualType field_type) const {
    return config_.opaque_slots.contains(field) || IsVoidPtrType(field_type);
  }

  bool IsAllowedExternalCall(std::string_view name) const {
    return config_.allowed_external_calls.contains(name) ||
           config_.caller_defs.contains(name);
  }

  // ---- Globals ----

  static bool IsConstTableArrayOf(const VarDecl *absl_nonnull v,
                                  const VarDecl *absl_nonnull rv) {
    QualType t = v->getType().getCanonicalType();
    if (!t->isArrayType() || !t.isConstQualified()) {
      return false;
    }
    QualType el = t->getAsArrayTypeUnsafe()->getElementType();
    return el->isPointerType() && el->getPointeeType().isConstQualified() &&
           el->getPointeeType().getUnqualifiedType() ==
               rv->getType().getCanonicalType().getUnqualifiedType();
  }

  // Returns nothing: it refuses what `ref`, in the initialiser of `v`, may not
  // name there.
  void CheckGlobalRef(const DeclRefExpr *absl_nonnull ref,
                      const VarDecl *absl_nonnull v, std::string_view where) {
    const auto *fn = llvm::dyn_cast<FunctionDecl>(ref->getDecl());
    if (fn != nullptr && IsSensitiveFn(fn) &&
        !config_.cb_table_vars.contains(v->getCanonicalDecl())) {
      Refuse(where, "sensitive function stored in non-cb-table global");
    }
    const auto *rv = llvm::dyn_cast<VarDecl>(ref->getDecl());
    if (rv != nullptr &&
        config_.cb_table_vars.contains(rv->getCanonicalDecl()) &&
        !IsConstTableArrayOf(v, rv)) {
      Refuse(where, "callback table aliased in another global");
    }
  }

  void CheckGlobalInit(const VarDecl *absl_nonnull v, std::string_view where,
                       bool is_cb) {
    if (!v->hasInit()) {
      return;
    }
    ParentCollector parents;
    parents.TraverseStmt(const_cast<Expr *>(v->getInit()));
    Statements st;
    st.TraverseStmt(const_cast<Expr *>(v->getInit()));
    CheckContext cctx{.where = where,
                      .ctx = v->getASTContext(),
                      .fn = nullptr,
                      .in_cb_table_init = is_cb};
    for (const Stmt *s : st.all) {
      if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(s)) {
        CheckGlobalRef(ref, v, where);
      }
      RecordOpaqueStoreStmt(s, where, nullptr, cctx.ctx);
      if (!CheckOwnFunctionCast(s, cctx) ||
          !CheckPartAddress(s, cctx, parents.parent) ||
          !CheckUnionStmt(s, cctx) ||
          (StmtTouchesTracked(s) &&
           !CheckTrackedStmt(s, cctx, parents.parent))) {
        return;
      }
    }
  }

  // Whether what is declared at `at` is of one of `macros_that_read`.
  bool OnlyReads(clang::SourceLocation at, const ASTContext &ctx) const {
    return !config_.macros_that_read.empty() &&
           config_.macros_that_read.contains(MacroAround(at, ctx));
  }

  void CheckGlobals() {
    for (const VarDecl *v : prog_.variables()) {
      if (IsDiscardedGlobal(v) ||
          OnlyReads(v->getLocation(), v->getASTContext())) {
        continue;
      }
      std::string where =
          absl::StrCat(prog_.FileOf(v), ":", v->getName().str());
      TrackedTypeInfo info = types_.InfoOfType(v->getType());
      if (info.mask() != 0) {
        Refuse(where, "global variable of tracked type");
        continue;
      }
      bool is_cb = info.has_cb_table ||
                   config_.cb_table_vars.contains(v->getCanonicalDecl());
      if (is_cb && !v->getType().isConstQualified()) {
        Refuse(where, "non-const callback table global");
      }
      CheckGlobalInit(v, where, is_cb);
    }
  }

  // ---- Signatures ----

  bool RefuseSignature(const FuseFunction &f) {
    if (f.decl->isVariadic() &&
        absl::c_any_of(f.decl->parameters(),
                       [&](const ParmVarDecl *absl_nonnull p) {
                         return types_.IsTracked(p->getType());
                       })) {
      Refuse(f.where, "variadic function taking tracked type");
      return true;
    }
    QualType rt = f.decl->getReturnType();
    if (!rt->isPointerType() && types_.IsTracked(rt)) {
      Refuse(f.where, "returns tracked record by value");
      return true;
    }
    bool takes_by_val =
        absl::c_any_of(f.decl->parameters(),
                       [&](const ParmVarDecl *absl_nonnull p) {
                         return !p->getType()->isPointerType() &&
                                types_.IsTracked(p->getType());
                       });
    if (takes_by_val) {
      Refuse(f.where, "takes tracked record by value");
      return true;
    }
    return false;
  }

  // ---- Idioms ----

  void RecordOpaqueStore(std::string_view where,
                         const FuseFunction *absl_nullable fn,
                         std::string slot, QualType rhs_type, bool is_null) {
    if (!is_null && types_.IsTracked(rhs_type)) {
      tracked_stored_slots_.insert(slot);
    }
    res_.opaque_stores.push_back({
        .where = std::string(where),
        .fn = fn,
        .slot = std::move(slot),
        .rhs_type = rhs_type,
        .is_null = is_null,
    });
  }

  bool Excused(const Stmt *absl_nonnull node, ExcuseRule rule) const {
    return excuses_.contains({node, rule});
  }

  // Whether `m` stands in the type of `access`'s cast, or is what sizeof asks
  // for: neither is evaluated.
  static bool IsUnevaluatedName(const MemberExpr *absl_nonnull m,
                                const VolatileAccess &access,
                                const ParentMap &parent) {
    // Ends at the function's body at the latest.
    for (const Stmt *cur = m;;) {
      const Stmt *p = parent.at(cur);
      if (llvm::isa<clang::UnaryExprOrTypeTraitExpr>(p)) {
        return true;
      }
      if (p == access.cast) {
        return cur != access.cast->getSubExpr();
      }
      if (!llvm::isa<clang::ParenExpr, clang::ImplicitCastExpr,
                     clang::GenericSelectionExpr>(p)) {
        return false;
      }
      cur = p;
    }
  }

  void ExcuseContainerOf(const ContainerOfInfo &co, const ParentMap &parent) {
    if (co.cast != nullptr) {
      excuses_.insert({co.cast, ExcuseRule::kVoidToTracked});
    }
    excuses_.insert({co.src_ptr, ExcuseRule::kPartAddress});
    excuses_.insert({co.base, ExcuseRule::kPartAddress});
    for (auto up = parent.find(co.src_ptr);
         config_.allow_container_of_tracked && up != parent.end() &&
         llvm::isa<clang::ParenExpr, CastExpr>(up->second);
         up = parent.find(up->second)) {
      excuses_.insert({up->second, ExcuseRule::kTrackedToVoid});
    }
  }

  void ExcuseReadOnce(const StmtExpr *absl_nonnull se,
                      const VolatileAccess &access, const ParentMap &parent) {
    if (NameOfField(FieldOf(access.slot)) != kFilePrivateData) {
      return;
    }
    excuses_.insert({access.addr, ExcuseRule::kOpaqueAddr});
    Statements st;
    st.TraverseStmt(const_cast<StmtExpr *>(se));
    for (const Stmt *s : st.all) {
      const auto *m = llvm::dyn_cast<MemberExpr>(s);
      if (m != nullptr && FieldOf(m) == FieldOf(access.slot) &&
          IsUnevaluatedName(m, access, parent)) {
        excuses_.insert({m, ExcuseRule::kOpaqueRaw});
      }
    }
  }

  void CollectStmtExprIdiom(const StmtExpr *absl_nonnull se,
                            const FuseFunction &f, const ParentMap &parent) {
    const ASTContext &ctx = f.decl->getASTContext();
    if (std::optional<ContainerOfInfo> co = CanonicalContainerOf(se, ctx);
        co.has_value()) {
      excuses_.insert({se, ExcuseRule::kStatementExpr});
      ExcuseContainerOf(*co, parent);
      return;
    }
    // The container_of and the READ_ONCE inside either are idioms themselves.
    if (IsListFirstEntryOrNull(se, ctx).has_value() ||
        AllocStmtExprZeroed(se, prog_, types_, ctx).has_value()) {
      excuses_.insert({se, ExcuseRule::kStatementExpr});
      return;
    }
    if (std::optional<VolatileAccess> read =
            MatchReadOnceMember(se, ctx, /*require_void_ptr=*/true);
        read.has_value()) {
      ExcuseReadOnce(se, *read, parent);
      CheckOpaqueReadUse(se, NameOfField(FieldOf(read->slot)), f, parent,
                         types_.IsTracked(read->slot->getBase()->getType()));
    }
  }

  void CollectDoStmtIdiom(const DoStmt *absl_nonnull ds, const FuseFunction &f) {
    const ASTContext &ctx = f.decl->getASTContext();
    if (const CastExpr *cast = WriteOnceConstCbTableCast(ds, types_, ctx);
        cast != nullptr) {
      excuses_.insert({cast, ExcuseRule::kVolatileCast});
      return;
    }
    std::optional<WriteOnce> write = MatchWriteOnceVoidField(ds, ctx);
    if (!write.has_value()) {
      return;
    }
    std::string slot = NameOfField(FieldOf(write->to.slot));
    QualType rhs_type = write->store->getRHS()->IgnoreParenCasts()->getType();
    bool is_null = IsNullExpr(write->store->getRHS(), ctx);
    if (!is_null && types_.IsTracked(rhs_type) &&
        !config_.opaque_slots.contains(slot)) {
      return;
    }
    if (const Stmt *foreign =
            ForeignEffectIn(ds, ctx, {write->store}, NoOwnCall);
        foreign != nullptr) {
      Refuse(f.where, absl::StrCat("foreign effect inside WRITE_ONCE",
                                   LocationAndNodeSource(foreign, ctx)));
    }
    if (slot == kFilePrivateData) {
      excuses_.insert({write->to.addr, ExcuseRule::kOpaqueAddr});
    }
    RecordOpaqueStore(f.where, &f, std::move(slot), rhs_type, is_null);
  }

  void CollectIdioms(const FuseFunction &f, const ParentMap &parent) {
    const ASTContext &ctx = f.decl->getASTContext();
    for (const Stmt *s : f.stmts) {
      if (const auto *se = llvm::dyn_cast<StmtExpr>(s)) {
        CollectStmtExprIdiom(se, f, parent);
      } else if (const auto *cast = llvm::dyn_cast<CastExpr>(s)) {
        if (std::optional<ContainerOfInfo> co =
                CanonicalDirectContainerOf(cast, ctx);
            co.has_value()) {
          ExcuseContainerOf(*co, parent);
        } else if (const BinaryOperator *past = AddressPast(cast, parent, ctx)) {
          excuses_.insert({cast, ExcuseRule::kTrackedToVoid});
          excuses_.insert({past, ExcuseRule::kAddressPast});
        }
      } else if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s)) {
        if (const UnaryOperator *addr = MatchRbNodeSelfOp(bin, ctx, parent);
            addr != nullptr) {
          excuses_.insert({addr, ExcuseRule::kMemberAddrCast});
        }
      } else if (const auto *ds = llvm::dyn_cast<DoStmt>(s)) {
        CollectDoStmtIdiom(ds, f);
      }
    }
  }

  // ---- Opaque slot recording & read-use checking ----

  void RecordSlotsFilledBy(const CallExpr *absl_nonnull call,
                           std::string_view where,
                           const FuseFunction *absl_nullable f,
                           const ASTContext &ctx) {
    const FunctionDecl *callee = call->getDirectCallee();
    if (callee == nullptr || prog_.Ours(callee) != nullptr) {
      return;
    }
    for (unsigned i = 0; i < call->getNumArgs(); ++i) {
      auto it = config_.slots_filled_by.find(
          absl::StrCat(NameOf(callee), " ", i));
      if (it != config_.slots_filled_by.end()) {
        RecordOpaqueStore(where, f, it->second,
                          call->getArg(i)->IgnoreParenCasts()->getType(),
                          IsNullExpr(call->getArg(i), ctx));
      } else if ((prog_.FileOf(callee) == kIomapHeader ||
                  config_.caller_defs.contains(NameOf(callee))) &&
                 IsVoidPtrType(call->getArg(i)->getType()) &&
                 !IsNullExpr(call->getArg(i), ctx)) {
        Refuse(where, absl::StrCat("gives ", NameOf(callee),
                                   " a void * that is not followed",
                                   LocationText(call, ctx)));
      }
    }
  }

  // `f` is null for what a global is initialised with.
  void RecordOpaqueStoreStmt(const Stmt *absl_nonnull s, std::string_view where,
                             const FuseFunction *absl_nullable f,
                             const ASTContext &ctx) {
    if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
        bin != nullptr && bin->getOpcode() == clang::BO_Assign) {
      const MemberExpr *lm = MemberOf(bin->getLHS()->IgnoreParenCasts());
      if (lm != nullptr) {
        std::string slot = NameOfField(FieldOf(lm));
        if (IsOpaqueSlotField(slot, FieldOf(lm)->getType())) {
          RecordOpaqueStore(where, f, std::move(slot),
                            bin->getRHS()->IgnoreParenCasts()->getType(),
                            IsNullExpr(bin->getRHS(), ctx));
        }
      }
    }
    if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
      RecordSlotsFilledBy(call, where, f, ctx);
    }
    const auto *init = llvm::dyn_cast<InitListExpr>(s);
    if (init == nullptr || !init->isSemanticForm()) {
      return;
    }
    const RecordDecl *ir = RecordOf(init->getType());
    if (ir == nullptr) {
      return;
    }
    std::string rec = RecordKey(ir);
    for (const auto &[fname, fexpr] : FieldsOf(init)) {
      std::string full = absl::StrCat(rec, ".", fname);
      if (IsOpaqueSlotField(full, fexpr->getType())) {
        RecordOpaqueStore(where, f, std::move(full),
                          fexpr->IgnoreParenCasts()->getType(),
                          IsNullExpr(fexpr, ctx));
      }
    }
  }

  // Whether the cast `c` reads the slot as a record type, which this then
  // notes.
  bool SettleRecordRead(const CastExpr *absl_nonnull c,
                        const Expr *absl_nonnull expr, const std::string &slot,
                        const FuseFunction &f) {
    const RecordDecl *r = RecordOf(c->getType());
    if (r == nullptr) {
      return false;
    }
    if (types_.IsTracked(c->getType())) {
      res_.opaque_reads[slot].insert(RecordKey(r));
      opaque_readers_[slot].insert(&f);
      return true;
    }
    if (config_.slot_types_of_others.contains(
            absl::StrCat(slot, " ", RecordKey(r)))) {
      return true;
    }
    raw_opaque_reads_.push_back({
        .where = f.where,
        .fn = &f,
        .slot = slot,
        .as_other = true,
        .reason = absl::StrCat("reads opaque slot ", slot, " as ", RecordKey(r),
                               LocationText(expr, f.decl->getASTContext())),
    });
    return true;
  }

  void CheckOpaqueReadUse(const Expr *absl_nonnull expr,
                          const std::string &slot, const FuseFunction &f,
                          const ParentMap &parent, bool base_tracked) {
    const ASTContext &ctx = f.decl->getASTContext();
    const Stmt *p = ParentPastL2R(expr, parent);
    if (IsPtrComparisonParent(p, expr)) {
      return;
    }
    if (const auto *b = llvm::dyn_cast<BinaryOperator>(p);
        b != nullptr && b->getOpcode() == clang::BO_Assign &&
        b->getLHS()->IgnoreParenImpCasts() == expr) {
      return;
    }
    if (const auto *u = llvm::dyn_cast<UnaryOperator>(p);
        u != nullptr && u->getOpcode() == clang::UO_AddrOf) {
      RecordOpaqueSlotAddr(u, slot, f, parent, base_tracked);
      return;
    }
    if (const auto *c = llvm::dyn_cast<CastExpr>(p);
        c != nullptr && c->getCastKind() == clang::CK_BitCast &&
        SettleRecordRead(c, expr, slot, f)) {
      return;
    }
    if (Excused(expr, ExcuseRule::kOpaqueRaw)) {
      return;
    }
    raw_opaque_reads_.push_back({
        .where = f.where,
        .fn = &f,
        .slot = slot,
        .reason = absl::StrCat("raw void * use of opaque slot ", slot,
                               LocationText(expr, ctx)),
    });
  }

  void RecordOpaqueSlotAddr(const UnaryOperator *absl_nonnull u,
                            const std::string &slot, const FuseFunction &f,
                            const ParentMap &parent, bool base_tracked) {
    const ASTContext &ctx = f.decl->getASTContext();
    const Stmt *p = ParentPast(u, parent);
    const auto *b = llvm::dyn_cast<BinaryOperator>(p);
    const MemberExpr *lhs_m =
        b != nullptr && b->getOpcode() == clang::BO_Assign
            ? MemberOf(b->getLHS()->IgnoreParenCasts())
            : nullptr;
    if (lhs_m != nullptr && lhs_m->getType()->isPointerType() &&
        IsVoidPtrType(lhs_m->getType()->getPointeeType())) {
      void_ptr_ptr_fields_.insert(NameOfField(FieldOf(lhs_m)));
      return;
    }
    std::string reason = absl::StrCat("takes address of opaque slot ", slot,
                                      LocationText(u, ctx));
    if (Excused(u, ExcuseRule::kOpaqueAddr)) {
      return;
    }
    if (base_tracked) {
      Refuse(f.where, reason);
      return;
    }
    raw_opaque_reads_.push_back({
        .where = f.where,
        .fn = &f,
        .slot = slot,
        .reason = std::move(reason),
    });
  }

  // ---- Addresses of parts of tracked objects ----

  // Notes each container_of in `f` that does not give a tracked object: where
  // it is taken from a part of one, what it gives is a part too.
  void CollectContainersOfParts(const FuseFunction &f) {
    const ASTContext &ctx = f.decl->getASTContext();
    for (const Stmt *s : f.stmts) {
      const auto *se = llvm::dyn_cast<StmtExpr>(s);
      const auto *cast = llvm::dyn_cast<CastExpr>(s);
      std::optional<ContainerOfInfo> co;
      if (se != nullptr) {
        co = CanonicalContainerOf(se, ctx);
      } else if (cast != nullptr) {
        co = CanonicalDirectContainerOf(cast, ctx);
      }
      if (co.has_value() && !types_.InfoOfRecord(co->outer).tracked()) {
        containers_[s] = co->src_ptr;
      }
    }
  }

  // The pointer or the array that `->`, a subscript or `*` in `e` goes through;
  // null where `e` is none of them.
  static const Expr *absl_nullable PointerThrough(const Expr *absl_nonnull e) {
    if (const auto *m = llvm::dyn_cast<MemberExpr>(e)) {
      return m->getBase();
    }
    if (const auto *a = llvm::dyn_cast<clang::ArraySubscriptExpr>(e)) {
      return a->getBase();
    }
    const auto *u = llvm::dyn_cast<UnaryOperator>(e);
    return u == nullptr ? nullptr : u->getSubExpr();
  }

  // Where the part that an expression names is: the member of a tracked object
  // that it is in, or else what points to a struct that it is in.
  struct Named {
    const MemberExpr *absl_nullable member = nullptr;
    const Expr *absl_nullable pointer = nullptr;
  };

  // Goes through each struct and array on the way to `named`.
  Named WhereNamed(const Expr *absl_nonnull named) const {
    const Expr *e = named;
    for (;;) {
      e = e->IgnoreParens();
      const auto *m = llvm::dyn_cast<MemberExpr>(e);
      if (m != nullptr && types_.IsTracked(m->getBase()->getType())) {
        return {.member = m};
      }
      if (m != nullptr && !m->isArrow()) {
        e = m->getBase();
        continue;
      }
      const Expr *pointer = PointerThrough(e);
      const Expr *array = pointer == nullptr ? nullptr : DecayedArray(pointer);
      if (array == nullptr) {
        return {.pointer = pointer};
      }
      e = array;
    }
  }

  // The part of a tracked object that `named` is.
  PartAddress PartNamed(const Expr *absl_nonnull named) const {
    Named at = WhereNamed(named);
    const MemberExpr *member = at.member;
    const Expr *pointer = at.pointer;
    if (member != nullptr) {
      return {.member = NameOfField(FieldOf(member)),
              .by = named->IgnoreParens() == member ? nullptr : named};
    }
    if (pointer == nullptr) {
      return {};
    }
    return {.member = PartPointedTo(pointer).member, .by = named};
  }

  // What `s` takes the address of, by `&` or as an array decays; null for none.
  static const Expr *absl_nullable NamedByAddress(const Stmt *absl_nonnull s) {
    if (const auto *u = llvm::dyn_cast<UnaryOperator>(s)) {
      return u->getOpcode() == clang::UO_AddrOf ? u->getSubExpr() : nullptr;
    }
    const auto *decay = llvm::dyn_cast<clang::ImplicitCastExpr>(s);
    return decay == nullptr ? nullptr : DecayedArray(decay);
  }

  // The part whose address the variable or the field `e` may hold.
  PartAddress PartHeld(const Expr *absl_nonnull e) const {
    if (const MemberExpr *m = MemberOf(e)) {
      auto it = part_fields_.find(NameOfField(FieldOf(m)));
      return it == part_fields_.end() ? PartAddress{} : HeldBy(it->second, e);
    }
    const VarDecl *var = NamedVariable(e);
    auto it = var == nullptr ? part_vars_.end()
                             : part_vars_.find(var->getCanonicalDecl());
    return it == part_vars_.end() ? PartAddress{} : HeldBy(it->second, e);
  }

  // The expressions of which `e` may have the value, or a step from it.
  static std::vector<const Expr *> MayBeOf(const Expr *absl_nonnull e) {
    if (const auto *cast = llvm::dyn_cast<CastExpr>(e)) {
      return {cast->getSubExpr()};
    }
    if (const auto *cond = llvm::dyn_cast<ConditionalOperator>(e)) {
      return {cond->getTrueExpr(), cond->getFalseExpr()};
    }
    if (const auto *bin = llvm::dyn_cast<BinaryOperator>(e)) {
      return {bin->getLHS(), bin->getRHS()};
    }
    if (const auto *u = llvm::dyn_cast<UnaryOperator>(e)) {
      return {u->getSubExpr()};
    }
    const auto *se = llvm::dyn_cast<StmtExpr>(e);
    const Expr *last = se == nullptr ? nullptr : LastOf(se);
    return last == nullptr ? std::vector<const Expr *>{}
                           : std::vector<const Expr *>{last};
  }

  // The part whose address the pointer `e` may be, through each expression that
  // may give it its value.
  PartAddress PartPointedTo(const Expr *absl_nonnull e) const {
    std::vector<const Expr *> work = {e};
    while (!work.empty()) {
      const Expr *cur = work.back()->IgnoreParens();
      work.pop_back();
      if (PartAddress part = PartHeld(cur); !part.member.empty()) {
        return part;
      }
      if (auto it = containers_.find(cur); it != containers_.end()) {
        work.push_back(it->second);
        continue;
      }
      const Expr *named = NamedByAddress(cur);
      if (named == nullptr) {
        absl::c_copy(MayBeOf(cur), std::back_inserter(work));
        continue;
      }
      Named at = WhereNamed(named);
      const MemberExpr *member = at.member;
      const Expr *pointer = at.pointer;
      if (member != nullptr) {
        return {.member = NameOfField(FieldOf(member))};
      }
      if (pointer != nullptr) {
        work.push_back(pointer);
      }
    }
    return {};
  }

  static PartAddress HeldBy(PartAddress part, const Expr *absl_nonnull by) {
    part.by = by;
    return part;
  }

  // The part whose address `s` itself makes, or reads from a variable. An
  // object that is tracked by its own type is followed by that, and a slot for
  // a `void *` is checked where it is named.
  PartAddress AddressOfPart(const Stmt *absl_nonnull s) const {
    if (llvm::isa<DeclRefExpr, MemberExpr>(s)) {
      return PartHeld(llvm::cast<Expr>(s));
    }
    if (auto it = containers_.find(s); it != containers_.end()) {
      return HeldBy(PartPointedTo(it->second), llvm::cast<Expr>(s));
    }
    const Expr *named = NamedByAddress(s);
    if (named == nullptr || types_.IsTracked(named->getType()) ||
        config_.fields_checked.contains(NameOfLvalue(named))) {
      return {};
    }
    PartAddress part = PartNamed(named);
    part.in_array = llvm::isa<clang::ImplicitCastExpr>(s) ||
                    llvm::isa<clang::ArraySubscriptExpr>(named->IgnoreParens());
    return part;
  }

  // Notes that `held` may be `part`.
  static bool Hold(PartAddress &held, const PartAddress &part) {
    if (held.member.empty()) {
      held = part;
      return true;
    }
    bool fewer = held.in_array && !part.in_array;
    held.in_array &= part.in_array;
    return fewer;
  }

  // Whether what is stored in `field` is followed to who reads it: fs/fuse
  // alone does, and by this name alone.
  bool IsFollowed(const FieldDecl *absl_nonnull field) const {
    return !IsVoidPtrType(field->getType()) &&
           !field->getParent()->isUnion() &&
           prog_.FileOf(field).starts_with("fs/fuse/");
  }

  using SizedParameter = SyntaxGateConfig::SizedParameter;

  std::optional<SizedParameter> SizedOf(const FunctionDecl &callee) const {
    if (auto it = config_.sized_parameters.find(NameOf(&callee));
        it != config_.sized_parameters.end()) {
      return it->second;
    }
    auto it = sized_.find(prog_.Ours(&callee));
    return it == sized_.end() ? std::nullopt : std::optional(it->second);
  }

  // Whether the parameter `ref` is given here to a parameter of SizedOf, with
  // `size` for the size.
  bool IsGivenOnWithSize(const DeclRefExpr *absl_nonnull ref,
                         const VarDecl *absl_nonnull size,
                         const ParentMap &parent) const {
    const auto *call = llvm::dyn_cast<CallExpr>(ParentPast(ref, parent));
    const FunctionDecl *callee = call == nullptr ? nullptr : CalleeOf(call);
    std::optional<SizedParameter> to =
        callee == nullptr ? std::nullopt : SizedOf(*callee);
    return to.has_value() && call->getNumArgs() > std::max(to->at, to->size) &&
           call->getArg(to->at)->IgnoreParenCasts() == ref &&
           NamedVariable(call->getArg(to->size)) == size;
  }

  static bool IsOnlyRead(const DeclRefExpr *absl_nonnull ref,
                         const ParentMap &parent) {
    const Stmt *up = parent.at(ref);
    while (llvm::isa<clang::ParenExpr>(up)) {
      up = parent.at(up);
    }
    const auto *read = llvm::dyn_cast<CastExpr>(up);
    return read != nullptr && read->getCastKind() == clang::CK_LValueToRValue;
  }

  // Whether `f` only gives its parameter `at` on, each time to a parameter of
  // SizedOf and with `size`, which it never changes, for the size.
  bool OnlyGivesOnWithSize(const FuseFunction &f, SizedParameter own) const {
    const VarDecl *at = f.decl->getParamDecl(own.at);
    const VarDecl *size = f.decl->getParamDecl(own.size);
    if (!at->getType()->isPointerType() || !size->getType()->isIntegerType()) {
      return false;
    }
    const ParentMap &parent = parents_.at(&f);
    bool gives = false;
    for (const Stmt *s : f.stmts) {
      const auto *ref = llvm::dyn_cast<DeclRefExpr>(s);
      const VarDecl *named = ref == nullptr ? nullptr : NamedVariable(ref);
      if (named != at && named != size) {
        continue;
      }
      if (!IsOnlyRead(ref, parent) ||
          (named == at && !IsGivenOnWithSize(ref, size, parent))) {
        return false;
      }
      gives |= named == at;
    }
    return gives;
  }

  void FindSizedParametersOf(const FuseFunction &f) {
    for (unsigned at = 0; at < f.decl->getNumParams(); ++at) {
      for (unsigned size = 0; size < f.decl->getNumParams(); ++size) {
        if (OnlyGivesOnWithSize(f, {.at = at, .size = size})) {
          sized_[&f] = {.at = at, .size = size};
        }
      }
    }
  }

  // Finds the functions of fs/fuse that copy no more of what a parameter of
  // theirs points to than another one says, as `sized_parameters` do.
  void FindSizedParameters() {
    if (config_.sized_parameters.empty()) {
      return;
    }
    for (size_t before = sized_.size() + 1; before != sized_.size();) {
      before = sized_.size();
      for (const auto &f : prog_.functions()) {
        FindSizedParametersOf(*f);
      }
    }
  }

  // Whether `use` gives the address `e` of a part to a parameter of SizedOf,
  // with a size that the part has.
  bool IsGivenWithItsSize(const ValueUse &use,
                          const Expr *absl_nonnull e) const {
    const auto *call = llvm::dyn_cast<CallExpr>(use.at);
    const FunctionDecl *callee = call == nullptr ? nullptr : CalleeOf(call);
    if (callee == nullptr || !e->getType()->isPointerType()) {
      return false;
    }
    std::optional<SizedParameter> sized = SizedOf(*callee);
    if (!sized.has_value() ||
        call->getNumArgs() <= std::max(sized->at, sized->size) ||
        call->getArg(sized->at) != use.value) {
      return false;
    }
    const ASTContext &ctx = callee->getASTContext();
    std::optional<int64_t> size = ConstantOf(call->getArg(sized->size), ctx);
    return size.has_value() &&
           *size <= SizeOf(e->getType()->getPointeeType(), ctx);
  }

  // Whether what `s` makes or reads adds to what a variable or a field may
  // hold.
  bool FollowPart(const Stmt *absl_nonnull s, const ParentMap &parent) {
    PartAddress part = AddressOfPart(s);
    if (part.member.empty()) {
      return false;
    }
    bool grew = false;
    ValueUse use = UseOf(llvm::cast<Expr>(s), parent);
    if (IsGivenWithItsSize(use, llvm::cast<Expr>(s))) {
      return false;
    }
    if (const FieldDecl *field = FieldGiven(use);
        field != nullptr && IsFollowed(field)) {
      grew |= Hold(part_fields_[NameOfField(field)], part);
    }
    for (const VarDecl *to : VariablesGiven(use, prog_)) {
      grew |= Hold(part_vars_[to->getCanonicalDecl()], part);
    }
    return grew;
  }

  // Finds the variables and the fields that such an address goes to.
  void FollowParts() {
    bool grew = true;
    while (grew) {
      grew = false;
      for (const auto &fp : prog_.functions()) {
        for (const Stmt *s : fp->stmts) {
          grew |= FollowPart(s, parents_.at(fp.get()));
        }
      }
    }
  }

  // Why the cast of the address `e` of a part may reach another part; empty
  // where it cannot.
  std::string_view WhyCastLeaves(const CastExpr *absl_nonnull cast,
                                 const Expr *absl_nonnull e) const {
    return cast->getCastKind() == clang::CK_PointerToBoolean ||
                   cast->getCastKind() == clang::CK_ToVoid ||
                   Excused(e, ExcuseRule::kMemberAddrCast)
               ? ""
               : "casts address of member $0";
  }

  // Why passing the address of a part to `call` may reach another part, where
  // `given` says that a parameter takes it; empty where it cannot.
  std::string_view WhyCallLeaves(const CallExpr *absl_nonnull call,
                                 bool given) const {
    // CheckExtCallStmt asks what a function of others may be given.
    const FunctionDecl *callee = call->getDirectCallee();
    if (given || (callee != nullptr && prog_.Ours(callee) == nullptr)) {
      return "";
    }
    return callee == nullptr ? "gives an indirect call the address of member $0"
                             : "gives no parameter the address of member $0";
  }

  // Why giving the local `var` the address of a part may reach another part;
  // empty where it cannot.
  static std::string_view WhyLocalLeaves(const VarDecl *absl_nonnull var) {
    if (var->hasAttr<clang::CleanupAttr>()) {
      return "gives a cleanup the address of member $0";
    }
    return IsVoidPtrType(var->getType())
               ? "stores address of member $0 in void *"
               : "";
  }

  // Why the operator `bin` on the address `e` of a part may reach another part;
  // empty where it cannot.
  std::string_view WhyBinaryLeaves(const BinaryOperator *absl_nonnull bin,
                                   const ValueUse &use,
                                   const Expr *absl_nonnull e, bool in_array,
                                   const CheckContext &cctx) const {
    if (bin->getOpcode() == clang::BO_Assign && bin->getRHS() == use.value &&
        IsStoreWithItsSize(bin, e, cctx)) {
      return "";
    }
    if (bin->getOpcode() == clang::BO_Assign) {
      return bin->getLHS() == use.value ? "" : "stores address of member $0";
    }
    const Expr *other =
        bin->getLHS() == use.value ? bin->getRHS() : bin->getLHS();
    return bin->isComparisonOp() || bin->isLogicalOp() ||
                   bin->getOpcode() == clang::BO_Comma ||
                   (in_array && StaysInArray(use.value, other, 0, cctx.ctx))
               ? ""
               : "pointer arithmetic on member $0";
  }

  // Why the operator `u` on the address of a part may reach another part; empty
  // where it cannot.
  static std::string_view WhyUnaryLeaves(const UnaryOperator *absl_nonnull u,
                                         bool in_array) {
    if (u->getOpcode() == clang::UO_Deref || u->getOpcode() == clang::UO_LNot ||
        (in_array && u->isIncrementDecrementOp())) {
      return "";
    }
    return u->getOpcode() == clang::UO_AddrOf
               ? "takes address of a pointer to member $0"
               : "pointer arithmetic on member $0";
  }

  // Why the subscript `at` of the address `value` of a part may reach another
  // part; empty where it cannot.
  static std::string_view WhySubscriptLeaves(
      const clang::ArraySubscriptExpr *absl_nonnull at,
      const Expr *absl_nonnull value, bool in_array, const ASTContext &ctx) {
    bool stays = in_array ? StaysInArray(value, at->getIdx(), 1, ctx)
                          : ConstantOf(at->getIdx(), ctx) == 0;
    return stays ? "" : "subscript on member $0";
  }

  // Why the use of the address `e` of a part may reach another part, with `$0`
  // for the member; empty where it cannot.
  std::string_view WhyLeavesPart(const ValueUse &use, const Expr *absl_nonnull e,
                                 bool in_array, const CheckContext &cctx) const {
    if (cctx.fn == nullptr || !config_.allow_unconverted_field_addr) {
      return "takes address of member $0";
    }
    if (Excused(e, ExcuseRule::kPartAddress)) {
      return "";
    }
    if (const auto *cast = llvm::dyn_cast<CastExpr>(use.at)) {
      return WhyCastLeaves(cast, e);
    }
    std::vector<const VarDecl *> to = VariablesGiven(use, prog_);
    if (const auto *call = llvm::dyn_cast<CallExpr>(use.at)) {
      return WhyCallLeaves(call, !to.empty());
    }
    if (!to.empty() && to.front()->hasLocalStorage()) {
      return WhyLocalLeaves(to.front());
    }
    if (const FieldDecl *field = FieldGiven(use);
        field != nullptr && IsFollowed(field)) {
      return "";
    }
    if (const auto *bin = llvm::dyn_cast<BinaryOperator>(use.at)) {
      return WhyBinaryLeaves(bin, use, e, in_array, cctx);
    }
    if (const auto *u = llvm::dyn_cast<UnaryOperator>(use.at)) {
      return WhyUnaryLeaves(u, in_array);
    }
    if (const auto *at = llvm::dyn_cast<clang::ArraySubscriptExpr>(use.at)) {
      return WhySubscriptLeaves(at, use.value, in_array, cctx.ctx);
    }
    if (llvm::isa<ReturnStmt>(use.at)) {
      return "returns address of member $0";
    }
    return llvm::isa<MemberExpr, ConditionalOperator, clang::CompoundStmt,
                     clang::IfStmt, clang::WhileStmt, DoStmt, clang::ForStmt,
                     clang::UnaryExprOrTypeTraitExpr>(use.at)
               ? ""
               : "stores address of member $0";
  }

  // Whether `index` from `array` is not known to leave it: a number that is
  // beyond its end, less `room`, does.
  static bool StaysInArray(const Expr *absl_nonnull array,
                           const Expr *absl_nonnull index, int64_t room,
                           const ASTContext &ctx) {
    const Expr *whole = DecayedArray(array);
    const auto *type =
        whole == nullptr ? nullptr : ctx.getAsConstantArrayType(whole->getType());
    std::optional<int64_t> at = ConstantOf(index, ctx);
    return type == nullptr || !at.has_value() ||
           (*at >= 0 && *at + room <= static_cast<int64_t>(type->getZExtSize()));
  }

  // Whether `store` puts the address `e` in a slot of `sized_slots`, and the
  // function gives the same object no size but one that the part has.
  bool IsStoreWithItsSize(const BinaryOperator *absl_nonnull store,
                          const Expr *absl_nonnull e,
                          const CheckContext &cctx) const {
    const MemberExpr *slot = MemberOf(store->getLHS()->IgnoreParens());
    if (slot == nullptr ||
        !config_.sized_slots.contains(NameOfField(FieldOf(slot)))) {
      return false;
    }
    int64_t has =
        cctx.ctx.getTypeSizeInChars(e->getType()->getPointeeType())
            .getQuantity();
    bool sized = false;
    for (const Stmt *s : cctx.fn->stmts) {
      const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
      const MemberExpr *size = bin == nullptr || !bin->isAssignmentOp()
                                   ? nullptr
                                   : MemberOf(bin->getLHS()->IgnoreParens());
      if (size == nullptr || FieldOf(size)->getName() != "size" ||
          !IsSameExpr(size->getBase(), slot->getBase(), cctx.ctx)) {
        continue;
      }
      std::optional<int64_t> given = ConstantOf(bin->getRHS(), cctx.ctx);
      if (bin->getOpcode() != clang::BO_Assign || !given.has_value() ||
          *given > has) {
        return false;
      }
      sized = true;
    }
    return sized;
  }

  // A function of fs/fuse's own has its one type wherever its address goes:
  // MayCall finds by that who may be called. Those that TRACE_EVENT writes are
  // called by the kernel's tracepoints, not by fs/fuse.
  bool CheckOwnFunctionCast(const Stmt *absl_nonnull s,
                            const CheckContext &cctx) {
    const auto *cast = llvm::dyn_cast<CastExpr>(s);
    const auto *ref = cast == nullptr ? nullptr
                                      : llvm::dyn_cast<DeclRefExpr>(
                                            cast->getSubExpr()->IgnoreParenCasts());
    const auto *fn =
        ref == nullptr ? nullptr : llvm::dyn_cast<FunctionDecl>(ref->getDecl());
    if (prog_.Ours(fn) == nullptr || cast->getType()->isVoidType() ||
        cast->getType()->isBooleanType() ||
        (cast->getType()->isPointerType() &&
         cast->getType()->getPointeeType().getCanonicalType() ==
             fn->getType().getCanonicalType()) ||
        MacroAround(*s, cctx.ctx) == "TRACE_EVENT") {
      return true;
    }
    Refuse(cctx.where, absl::StrCat("casts ", NameOf(fn), " to another type",
                                    LocationText(s, cctx.ctx)));
    return false;
  }

  bool CheckPartAddress(const Stmt *absl_nonnull s, const CheckContext &cctx,
                        const ParentMap &parent) {
    PartAddress part = AddressOfPart(s);
    if (part.member.empty()) {
      return true;
    }
    const auto *e = llvm::cast<Expr>(s);
    std::string_view why = WhyLeavesPart(
        UseOf(e, parent), e, part.in_array, cctx);
    if (why.empty()) {
      return true;
    }
    const Expr *by = part.by;
    Refuse(cctx.where, absl::StrCat(absl::StrReplaceAll(why, {{"$0", part.member}}),
                                    by == nullptr
                                        ? LocationText(s, cctx.ctx)
                                        : LocationAndNodeSource(by, cctx.ctx)));
    return false;
  }

  // ---- Tracked-touch predicates ----

  bool ArgTouchesTracked(const Expr *absl_nonnull a) const {
    if (types_.IsTracked(a->getType()) ||
        types_.IsTracked(a->IgnoreParenCasts()->getType())) {
      return true;
    }
    return ArgIsPart(a);
  }

  // Whether the argument `a` of `call` is an address that it is given with its
  // size, by IsGivenWithItsSize.
  bool IsPartWithItsSize(const Expr *absl_nonnull a,
                         const CallExpr *absl_nonnull call) const {
    return !types_.IsTracked(a->IgnoreParenCasts()->getType()) &&
           IsGivenWithItsSize({.at = call, .value = a}, a->IgnoreParenCasts());
  }

  // Whether the argument `a` is an address of a part of a tracked object.
  bool ArgIsPart(const Expr *absl_nonnull a) const {
    Statements st;
    st.TraverseStmt(const_cast<Expr *>(a));
    return absl::c_any_of(st.all, [&](const Stmt *absl_nonnull s) {
      return !AddressOfPart(s).member.empty() && ArgHasValueOf(a, s);
    });
  }

  // Whether `s`, in the argument `a`, is what gives it its value.
  static bool ArgHasValueOf(const Expr *absl_nonnull a,
                            const Stmt *absl_nonnull s) {
    ParentCollector parents;
    parents.TraverseStmt(const_cast<Expr *>(a));
    return UseOf(llvm::cast<Expr>(s), parents.parent).value == a;
  }

  bool BinaryTouchesTracked(const BinaryOperator *absl_nonnull bin) const {
    if (types_.IsTracked(bin->getLHS()->getType()) ||
        types_.IsTracked(bin->getRHS()->getType())) {
      return true;
    }
    if (!bin->isAssignmentOp()) {
      return false;
    }
    const MemberExpr *lm = MemberOf(bin->getLHS()->IgnoreParenCasts());
    return lm != nullptr &&
           types_.InfoOfType(lm->getBase()->getType()).has_cb_table;
  }

  bool UnaryTouchesTracked(const UnaryOperator *absl_nonnull u) const {
    const Expr *sub = u->getSubExpr()->IgnoreParens();
    const MemberExpr *m =
        u->getOpcode() == clang::UO_AddrOf ? MemberOf(sub) : nullptr;
    return (m != nullptr && types_.IsTracked(m->getBase()->getType())) ||
           types_.IsTracked(sub->getType());
  }

  bool ExprTouchesTracked(const Expr *absl_nonnull expr) const {
    if (types_.IsTracked(expr->getType())) {
      return true;
    }
    if (const auto *m = llvm::dyn_cast<MemberExpr>(expr)) {
      return types_.IsTracked(m->getBase()->getType());
    }
    if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(expr)) {
      const auto *fn = llvm::dyn_cast<FunctionDecl>(ref->getDecl());
      const auto *vd = llvm::dyn_cast<VarDecl>(ref->getDecl());
      return IsSensitiveFn(fn) ||
             (vd != nullptr &&
              config_.cb_table_vars.contains(vd->getCanonicalDecl()));
    }
    if (const auto *u = llvm::dyn_cast<UnaryOperator>(expr)) {
      return UnaryTouchesTracked(u);
    }
    if (const auto *cast = llvm::dyn_cast<CastExpr>(expr)) {
      return types_.IsTracked(cast->getSubExpr()->getType());
    }
    if (const auto *call = llvm::dyn_cast<CallExpr>(expr)) {
      return absl::c_any_of(call->arguments(),
                            [&](const Expr *absl_nonnull a) {
                              return ArgTouchesTracked(a) &&
                                     !IsPartWithItsSize(a, call);
                            });
    }
    if (const auto *bin = llvm::dyn_cast<BinaryOperator>(expr)) {
      return BinaryTouchesTracked(bin);
    }
    const auto *off = llvm::dyn_cast<clang::OffsetOfExpr>(expr);
    return off != nullptr && types_.IsTracked(off->getTypeSourceInfo()->getType());
  }

  bool StmtTouchesTracked(const Stmt *absl_nonnull s) const {
    if (const auto *expr = llvm::dyn_cast<Expr>(s)) {
      return ExprTouchesTracked(expr);
    }
    if (const auto *ds = llvm::dyn_cast<DeclStmt>(s)) {
      return absl::c_any_of(ds->decls(), [&](const Decl *absl_nonnull d) {
        const auto *vd = llvm::dyn_cast<VarDecl>(d);
        return vd != nullptr && types_.IsTracked(vd->getType());
      });
    }
    if (const auto *ret = llvm::dyn_cast<ReturnStmt>(s);
        ret != nullptr && ret->getRetValue() != nullptr) {
      const Expr *rv = ret->getRetValue()->IgnoreParenCasts();
      const Expr *ad = AddressedBy(rv);
      const VarDecl *vd = ad == nullptr ? nullptr : NamedVariable(ad);
      return types_.IsTracked(ret->getRetValue()->getType()) ||
             (vd != nullptr &&
              config_.cb_table_vars.contains(vd->getCanonicalDecl()));
    }
    return false;
  }

  // ---- Per-StmtClass checks ----

  // Whether nothing is called with `vd` as its scope ends, or only what
  // `cleanups` names, for its very type.
  bool IsCleanupKnown(const VarDecl *absl_nonnull vd) const {
    const auto *cleanup = vd->getAttr<clang::CleanupAttr>();
    if (cleanup == nullptr) {
      return true;
    }
    const RecordDecl *r = RecordOf(vd->getType());
    return r != nullptr && prog_.Ours(cleanup->getFunctionDecl()) == nullptr &&
           config_.cleanups.contains(absl::StrCat(
               NameOf(cleanup->getFunctionDecl()), " ", RecordKey(r)));
  }

  bool CheckDeclVar(const VarDecl *absl_nonnull vd,
                    const DeclStmt *absl_nonnull ds,
                    const CheckContext &cctx) {
    if (types_.InfoOfType(vd->getType()).has_cb_table &&
        vd->getType()->isRecordType()) {
      Refuse(cctx.where, absl::StrCat("local callback table ",
                                      vd->getNameAsString(),
                                      LocationText(ds, cctx.ctx)));
      return false;
    }
    if (!IsCleanupKnown(vd)) {
      Refuse(cctx.where, absl::StrCat("cleanup of tracked variable ",
                                      vd->getNameAsString(),
                                      LocationText(ds, cctx.ctx)));
      return false;
    }
    if (vd->hasGlobalStorage()) {
      Refuse(cctx.where, absl::StrCat("static local variable of tracked type",
                                      LocationText(ds, cctx.ctx)));
      return false;
    }
    if (vd->getType().isVolatileQualified() ||
        (vd->getType()->isPointerType() &&
         vd->getType()->getPointeeType().isVolatileQualified())) {
      Refuse(cctx.where, absl::StrCat("volatile tracked variable",
                                      LocationText(ds, cctx.ctx)));
      return false;
    }
    return true;
  }

  bool CheckDeclStmt(const DeclStmt *absl_nonnull ds,
                     const CheckContext &cctx) {
    return absl::c_all_of(VarDeclsOf(ds), [&](const VarDecl *absl_nonnull vd) {
      return CheckDeclVar(vd, ds, cctx);
    });
  }

  bool CheckReturnStmt(const ReturnStmt *absl_nonnull ret,
                       const CheckContext &cctx) {
    const Expr *rv = ret->getRetValue()->IgnoreParenCasts();
    const Expr *ad = AddressedBy(rv);
    const VarDecl *vd = ad == nullptr ? nullptr : NamedVariable(ad);
    if (types_.InfoOfType(rv->getType()).has_cb_table ||
        (vd != nullptr &&
         config_.cb_table_vars.contains(vd->getCanonicalDecl()))) {
      Refuse(cctx.where, absl::StrCat("returns callback table pointer",
                                      LocationText(ret, cctx.ctx)));
      return false;
    }
    return true;
  }

  bool CheckDeclRefStmt(const DeclRefExpr *absl_nonnull ref,
                        const CheckContext &cctx, const ParentMap &parent) {
    if (ref->getType().isVolatileQualified()) {
      Refuse(cctx.where, absl::StrCat("volatile reference to tracked object",
                                      LocationText(ref, cctx.ctx)));
      return false;
    }
    if (const auto *vd = llvm::dyn_cast<VarDecl>(ref->getDecl());
        vd != nullptr && vd->hasGlobalStorage() &&
        types_.IsNonCbTracked(vd->getType())) {
      Refuse(cctx.where, absl::StrCat("access to tracked global ",
                                      vd->getNameAsString(),
                                      LocationText(ref, cctx.ctx)));
      return false;
    }
    const auto *fn = llvm::dyn_cast<FunctionDecl>(ref->getDecl());
    if (fn == nullptr || cctx.in_cb_table_init) {
      return true;
    }
    const Stmt *p = ParentPast(ref, parent);
    if (const auto *c = llvm::dyn_cast<CallExpr>(p);
        c != nullptr && c->getCallee()->IgnoreParenImpCasts() == ref) {
      return true;
    }
    if (const auto *c = llvm::dyn_cast<CallExpr>(p);
        config_.allow_cb_void_params && c != nullptr &&
        c->getDirectCallee() != nullptr &&
        config_.caller_defs.contains(NameOf(c->getDirectCallee()))) {
      return true;
    }
    Refuse(cctx.where, absl::StrCat("address of sensitive function ",
                                    NameOf(fn), " taken",
                                    LocationText(ref, cctx.ctx)));
    return false;
  }

  void RecordCbParamStore(const CallExpr *absl_nonnull c,
                          const FuseFunction &cb,
                          const FuseFunction &caller) {
    const ASTContext &ctx = caller.decl->getASTContext();
    for (const Expr *a : c->arguments()) {
      if (IsVoidPtrType(a->getType())) {
        RecordOpaqueStore(caller.where, &caller,
                          absl::StrCat(kCbParamPrefix, cb.where),
                          a->IgnoreParenCasts()->getType(), IsNullExpr(a, ctx));
      }
    }
  }

  bool CheckMemberStmt(const MemberExpr *absl_nonnull m,
                       const CheckContext &cctx) {
    if (m->getType().isVolatileQualified()) {
      Refuse(cctx.where,
             absl::StrCat("volatile member access on tracked object",
                          LocationText(m, cctx.ctx)));
      return false;
    }
    return true;
  }

  // Whether another member of the union `rec` may read what a tracked one has
  // as something else.
  bool MixesTracked(const RecordDecl *absl_nonnull rec) const {
    if (!rec->isUnion() || config_.unions_checked.contains(RecordKey(rec)) ||
        (rec->isAnonymousStructOrUnion() &&
         config_.structs_that_tell.contains(
             RecordKey(llvm::cast<RecordDecl>(rec->getParent()))))) {
      return false;
    }
    std::vector<QualType> tracked;
    size_t members = 0;
    for (const FieldDecl *each : rec->fields()) {
      ++members;
      if (types_.IsNonCbTracked(each->getType())) {
        tracked.push_back(each->getType().getCanonicalType());
      }
    }
    return !tracked.empty() &&
           (tracked.size() != members ||
            absl::c_any_of(tracked,
                           [&](QualType t) { return t != tracked.front(); }));
  }

  bool CheckUnionStmt(const Stmt *absl_nonnull s, const CheckContext &cctx) {
    const RecordDecl *rec = nullptr;
    if (const auto *m = llvm::dyn_cast<MemberExpr>(s)) {
      rec = FieldOf(m)->getParent();
    } else if (const auto *init = llvm::dyn_cast<InitListExpr>(s);
               init != nullptr && init->isSemanticForm()) {
      rec = init->getType()->getAsRecordDecl();
    }
    if (rec == nullptr || !MixesTracked(rec)) {
      return true;
    }
    Refuse(cctx.where, absl::StrCat("union member access on tracked type",
                                    LocationAndNodeSource(s, cctx.ctx)));
    return false;
  }

  bool CheckVoidFromOpaqueOrCbParam(const RecordDecl *absl_nonnull r,
                                    const Expr *absl_nonnull sub,
                                    const FuseFunction &f) {
    if (const MemberExpr *sm = MemberOf(sub)) {
      std::string slot = NameOfField(FieldOf(sm));
      res_.opaque_reads[slot].insert(RecordKey(r));
      opaque_readers_[slot].insert(&f);
      return true;
    }
    if (!config_.allow_cb_void_params) {
      return false;
    }
    const auto *pv = llvm::dyn_cast_or_null<ParmVarDecl>(NamedVariable(sub));
    if (pv != nullptr && !f.decl->isExternallyVisible()) {
      std::string cslot = absl::StrCat(kCbParamPrefix, f.where);
      res_.opaque_reads[cslot].insert(RecordKey(r));
      opaque_readers_[cslot].insert(&f);
      return true;
    }
    return false;
  }

  bool CheckVoidFromStmtExpr(const CastExpr *absl_nonnull cast,
                             const StmtExpr *absl_nonnull se,
                             const FuseFunction &f) {
    const ASTContext &ctx = f.decl->getASTContext();
    if (AllocStmtExprZeroed(se, prog_, types_, ctx).has_value()) {
      return true;
    }
    std::optional<VolatileAccess> read =
        MatchReadOnceMember(se, ctx, /*require_void_ptr=*/true);
    const RecordDecl *r =
        cast->getType()->getPointeeType()->getAsRecordDecl();
    if (!read.has_value() || r == nullptr) {
      return false;
    }
    std::string slot = NameOfField(FieldOf(read->slot));
    res_.opaque_reads[slot].insert(RecordKey(r));
    opaque_readers_[slot].insert(&f);
    return true;
  }

  // Whether the number `e` is a constant or has the value of an `int`, so that
  // it is too short for a pointer.
  static bool IsOfAnInt(const Expr *absl_nonnull e, const ASTContext &ctx) {
    return ConstantOf(e, ctx).has_value() ||
           ctx.getTypeSize(e->IgnoreParenCasts()->getType()) <=
               ctx.getTypeSize(ctx.IntTy);
  }

  // Whether `call` gives the number `e` to a function that only prints it, with
  // a format as printk's.
  static bool IsPrinted(const Expr *absl_nonnull e,
                        const CallExpr *absl_nonnull call) {
    const FunctionDecl *callee = call->getDirectCallee();
    const auto *format =
        callee == nullptr ? nullptr : callee->getAttr<clang::FormatAttr>();
    if (format == nullptr || format->getFirstArg() == 0 ||
        std::string_view(format->getType()->getName()) != "printf") {
      return false;
    }
    // The attribute counts from 1.
    for (auto i = static_cast<unsigned>(format->getFirstArg() - 1);
         i < call->getNumArgs(); ++i) {
      if (call->getArg(i)->IgnoreParenImpCasts() == e) {
        return true;
      }
    }
    return false;
  }

  // Whether `call`, of a function of linux/err.h, gives on no more of a tracked
  // object than an error.
  static bool GivesOnlyAnError(const CallExpr *absl_nonnull call,
                               std::string_view name, const CheckContext &cctx,
                               const ParentMap &parent) {
    if (name == "ERR_CAST") {
      return false;
    }
    if (name != "PTR_ERR") {
      return true;
    }
    const Stmt *p = ParentPast(call, parent);
    if (const auto *to = llvm::dyn_cast<CallExpr>(p)) {
      return IsPrinted(call, to);
    }
    const auto *number = llvm::dyn_cast<BinaryOperator>(p);
    const auto *cut = llvm::dyn_cast<CastExpr>(parent.at(call));
    return (number != nullptr && number->isComparisonOp()) ||
           (cut != nullptr && cut->getCastKind() == clang::CK_IntegralCast &&
            cctx.ctx.getTypeSize(cut->getType()) <=
                cctx.ctx.getTypeSize(cctx.ctx.IntTy));
  }

  bool CheckErrorCall(const CallExpr *absl_nonnull call,
                      const CheckContext &cctx, const ParentMap &parent) {
    const FunctionDecl *callee = call->getDirectCallee();
    if (callee == nullptr || prog_.Ours(callee) != nullptr ||
        GivesOnlyAnError(call, NameOf(callee), cctx, parent)) {
      return true;
    }
    if (config_.errors_followed && NameOf(callee) == "PTR_ERR") {
      res_.error_calls.insert(call);
      return true;
    }
    Refuse(cctx.where, absl::StrCat(NameOf(callee),
                                    " may give a tracked object on",
                                    LocationText(call, cctx.ctx)));
    return false;
  }

  bool CheckVoidToTrackedCast(const CastExpr *absl_nonnull cast,
                              const Expr *absl_nonnull sub,
                              const CheckContext &cctx) {
    if (IsNullExpr(sub, cctx.ctx)) {
      return true;
    }
    if (cctx.fn == nullptr) {
      Refuse(cctx.where, absl::StrCat("unverified void * cast to tracked type",
                                      LocationText(cast, cctx.ctx)));
      return false;
    }
    if (const auto *call = llvm::dyn_cast<CallExpr>(sub)) {
      const FunctionDecl *cf = call->getDirectCallee();
      if (cf != nullptr && prog_.Ours(cf) == nullptr &&
          (AllocCallZeroed(call, cf, prog_, cctx.ctx).has_value() ||
           (NameOf(cf) == "ERR_PTR" && prog_.IsKnown(*cf) &&
            IsOfAnInt(call->getArg(0), cctx.ctx)))) {
        return true;
      }
    }
    if (const auto *se = llvm::dyn_cast<StmtExpr>(sub);
        se != nullptr && CheckVoidFromStmtExpr(cast, se, *cctx.fn)) {
      return true;
    }
    if (const RecordDecl *r =
            cast->getType()->getPointeeType()->getAsRecordDecl();
        r != nullptr && CheckVoidFromOpaqueOrCbParam(r, sub, *cctx.fn)) {
      return true;
    }
    if (Excused(cast, ExcuseRule::kVoidToTracked)) {
      return true;
    }
    Refuse(cctx.where, absl::StrCat("unverified void * cast to tracked type",
                                    LocationAndNodeSource(cast, cctx.ctx)));
    return false;
  }

  bool IsAllowedVoidCallTarget(const CallExpr *absl_nonnull call,
                               const CastExpr *absl_nonnull cast) {
    const FunctionDecl *cf = call->getDirectCallee();
    if (cf == nullptr) {
      return false;
    }
    std::string_view n = NameOf(cf);
    if (prog_.Ours(cf) == nullptr &&
        (IsFreeHelper(n) || IsErrPtrHelper(n) || IsMemsetName(n) ||
         config_.caller_defs.contains(n) || IsAllowedExternalCall(n))) {
      return true;
    }
    if (IsFlOwnerTypedef(cast->getType()) && prog_.Ours(cf) != nullptr &&
        (types_.InfoOfType(cast->getSubExpr()->getType()).val_mask &
         config_.allow_typed_external_roots) != 0) {
      used_fl_owner_cast_ = true;
      return true;
    }
    return false;
  }

  bool IsAllowedVoidInitTarget(const InitListExpr *absl_nonnull init,
                               const CastExpr *absl_nonnull cast) const {
    const RecordDecl *ir = RecordOf(init->getType());
    if (ir == nullptr) {
      return false;
    }
    std::string rec = RecordKey(ir);
    return absl::c_any_of(FieldsOf(init), [&](const auto &kv) {
      return kv.second->IgnoreParenImpCasts() == cast->IgnoreParenImpCasts() &&
             config_.opaque_slots.contains(absl::StrCat(rec, ".", kv.first));
    });
  }

  bool IsAllowedVoidTarget(const CastExpr *absl_nonnull cast,
                           const ParentMap &parent) {
    const Stmt *p = ParentPast(cast, parent);
    if (const auto *di = llvm::dyn_cast<clang::DesignatedInitExpr>(p)) {
      p = ParentPast(di, parent);
    }
    if (const auto *call = llvm::dyn_cast<CallExpr>(p)) {
      return IsAllowedVoidCallTarget(call, cast);
    }
    if (const auto *bin = llvm::dyn_cast<BinaryOperator>(p);
        bin != nullptr && bin->getOpcode() == clang::BO_Assign) {
      const MemberExpr *lm = MemberOf(bin->getLHS()->IgnoreParenCasts());
      if (lm != nullptr &&
          config_.opaque_slots.contains(NameOfField(FieldOf(lm)))) {
        return true;
      }
      std::optional<VolatileAccess> to =
          MatchVolatileMemberDeref(bin->getLHS(), /*require_void_ptr=*/true);
      return to.has_value() &&
             config_.opaque_slots.contains(NameOfField(FieldOf(to->slot)));
    }
    const auto *init = llvm::dyn_cast<InitListExpr>(p);
    return init != nullptr && IsAllowedVoidInitTarget(init, cast);
  }

  bool CheckBitCastStmt(const CastExpr *absl_nonnull cast,
                        const CheckContext &cctx, const ParentMap &parent) {
    QualType dst = cast->getType();
    QualType src = cast->getSubExpr()->getType();
    const Expr *sub = cast->getSubExpr()->IgnoreParenImpCasts();
    if (IsVoidPtrType(src) && types_.IsNonCbTracked(dst)) {
      return CheckVoidToTrackedCast(cast, sub, cctx);
    }
    if (types_.IsNonCbTracked(src) && IsVoidPtrType(dst)) {
      if (IsAllowedVoidTarget(cast, parent) ||
          Excused(cast, ExcuseRule::kTrackedToVoid)) {
        return true;
      }
      Refuse(cctx.where, absl::StrCat("disallowed cast of tracked type to void *",
                                      LocationText(cast, cctx.ctx)));
      return false;
    }
    const Expr *bytes = AddressedBy(sub);
    const RecordDecl *as = dst->getPointeeType()->getAsRecordDecl();
    if (bytes != nullptr && as != nullptr &&
        config_.bytes_used_as.contains(
            absl::StrCat(NameOfLvalue(bytes), " ", RecordKey(as)))) {
      return true;
    }
    Refuse(cctx.where, absl::StrCat("disallowed pointer cast on tracked type",
                                    LocationText(cast, cctx.ctx)));
    return false;
  }

  bool CheckCastStmt(const CastExpr *absl_nonnull cast,
                     const CheckContext &cctx, const ParentMap &parent) {
    QualType dst = cast->getType();
    if (dst->isPointerType() && dst->getPointeeType().isVolatileQualified() &&
        types_.IsTracked(dst) && !Excused(cast, ExcuseRule::kVolatileCast)) {
      Refuse(cctx.where, absl::StrCat("volatile cast on tracked type",
                                      LocationText(cast, cctx.ctx)));
      return false;
    }
    switch (cast->getCastKind()) {
      case clang::CK_NoOp:
      case clang::CK_NullToPointer:
      case clang::CK_PointerToBoolean:
        return true;
      case clang::CK_LValueToRValue:
        if (dst->isRecordType() && types_.IsNonCbTracked(dst)) {
          Refuse(cctx.where,
                 absl::StrCat("whole-record copy of tracked type",
                              LocationAndNodeSource(cast, cctx.ctx)));
          return false;
        }
        return true;
      case clang::CK_BitCast:
        return CheckBitCastStmt(cast, cctx, parent);
      case clang::CK_IntegralToPointer:
        if (IsLinuxFdFileCast(cast)) {
          return true;
        }
        Refuse(cctx.where,
               absl::StrCat("disallowed cast kind on tracked type",
                            LocationAndNodeSource(cast, cctx.ctx)));
        return false;
      default:
        Refuse(cctx.where,
               absl::StrCat("disallowed cast kind on tracked type",
                            LocationAndNodeSource(cast, cctx.ctx)));
        return false;
    }
  }

  bool CheckAddrOfMember(const UnaryOperator *absl_nonnull u,
                         const MemberExpr *absl_nonnull m,
                         const CheckContext &cctx) {
    std::string fn = NameOfField(FieldOf(m));
    if (types_.IsNonCbTracked(m->getType()) && m->getType()->isPointerType()) {
      Refuse(cctx.where, absl::StrCat("takes address of tracked pointer field ",
                                      fn, LocationText(u, cctx.ctx)));
      return false;
    }
    if (cctx.fn == nullptr) {
      Refuse(cctx.where, absl::StrCat("takes address of member ", fn,
                                      LocationText(u, cctx.ctx)));
      return false;
    }
    // CheckPartAddress has asked for the rest.
    return true;
  }

  bool CheckUnaryStmt(const UnaryOperator *absl_nonnull u,
                      const CheckContext &cctx) {
    switch (u->getOpcode()) {
      case clang::UO_LNot:
      case clang::UO_Deref:
        return true;
      case clang::UO_AddrOf: {
        const Expr *sub = u->getSubExpr()->IgnoreParens();
        if (const MemberExpr *m = MemberOf(sub)) {
          return CheckAddrOfMember(u, m, cctx);
        }
        if (const VarDecl *vd = NamedVariable(sub);
            vd != nullptr &&
            (vd->hasLocalStorage() ||
             config_.cb_table_vars.contains(vd->getCanonicalDecl()))) {
          return true;
        }
        Refuse(cctx.where,
               absl::StrCat("disallowed address-of on tracked object",
                            LocationText(u, cctx.ctx)));
        return false;
      }
      default:
        Refuse(cctx.where,
               absl::StrCat("disallowed unary operator on tracked object",
                            LocationText(u, cctx.ctx)));
        return false;
    }
  }

  bool CheckBinaryStmt(const BinaryOperator *absl_nonnull bin,
                       const CheckContext &cctx) {
    if (bin->getOpcode() == clang::BO_Comma && IsSafeListComma(bin, types_)) {
      return true;
    }
    if (bin->getOpcode() == clang::BO_EQ || bin->getOpcode() == clang::BO_NE ||
        bin->getOpcode() == clang::BO_LAnd ||
        bin->getOpcode() == clang::BO_LOr ||
        Excused(bin, ExcuseRule::kAddressPast)) {
      return true;
    }
    if (bin->getOpcode() == clang::BO_Assign) {
      if (bin->getType()->isRecordType() &&
          types_.IsNonCbTracked(bin->getType())) {
        Refuse(cctx.where, absl::StrCat("record assignment on tracked type",
                                        LocationText(bin, cctx.ctx)));
        return false;
      }
      const MemberExpr *lm = MemberOf(bin->getLHS()->IgnoreParenCasts());
      if (lm != nullptr &&
          types_.InfoOfType(lm->getBase()->getType()).has_cb_table) {
        Refuse(cctx.where, absl::StrCat("mutation of callback table field",
                                        LocationText(bin, cctx.ctx)));
        return false;
      }
      return true;
    }
    Refuse(cctx.where,
           absl::StrCat("disallowed binary operator on tracked object",
                        LocationText(bin, cctx.ctx)));
    return false;
  }

  bool CheckConditionalStmt(const ConditionalOperator *absl_nonnull co,
                            const CheckContext &cctx) {
    if (IsNullExpr(co->getTrueExpr(), cctx.ctx) ||
        IsNullExpr(co->getFalseExpr(), cctx.ctx)) {
      return true;
    }
    if (config_.allow_same_type_ternary && co->getType()->isPointerType()) {
      return true;
    }
    Refuse(cctx.where, absl::StrCat("disallowed ternary on tracked type",
                                    LocationText(co, cctx.ctx)));
    return false;
  }

  bool ArgAllowedForTypedExternal(const Expr *absl_nonnull a,
                                  const FunctionDecl *absl_nonnull callee,
                                  unsigned idx) const {
    if (idx >= callee->getNumParams()) {
      return false;
    }
    QualType pt = callee->getParamDecl(idx)->getType();
    if (IsVoidPtrType(pt) ||
        (pt->isPointerType() && pt->getPointeeType()->isCharType())) {
      return false;
    }
    QualType at = a->IgnoreParenCasts()->getType();
    if (!types_.IsTracked(at)) {
      const Expr *ad = AddressedBy(a->IgnoreParenCasts());
      const MemberExpr *m = ad == nullptr ? nullptr : MemberOf(ad);
      return config_.allow_typed_field_addr_ext_calls ||
             (m != nullptr &&
              (types_.InfoOfType(m->getBase()->getType()).val_mask &
               config_.allow_typed_external_roots) != 0);
    }
    return at->isPointerType() &&
           (types_.InfoOfType(at).val_mask &
            config_.allow_typed_external_roots) != 0;
  }

  bool AllArgsAllowedForTypedExternal(
      const CallExpr *absl_nonnull call,
      const FunctionDecl *absl_nonnull callee) const {
    if (config_.allow_typed_external_roots == 0 &&
        !config_.allow_typed_field_addr_ext_calls) {
      return false;
    }
    for (unsigned i = 0; i < call->getNumArgs(); ++i) {
      const Expr *a = call->getArg(i);
      if (ArgTouchesTracked(a) && !ArgAllowedForTypedExternal(a, callee, i)) {
        return false;
      }
    }
    return true;
  }

  // Whether the memset `call` writes no further than the end of what its first
  // argument points to, by the type that it has before any cast.
  bool StaysInPart(const CallExpr *absl_nonnull call,
                   const ASTContext &ctx) const {
    const Expr *to = call->getArg(0)->IgnoreParenCasts();
    return config_.allow_zero_memset_of_parts &&
           to->getType()->isPointerType() && !types_.IsTracked(to->getType()) &&
           !IsVoidPtrType(to->getType()) &&
           ConstantOf(call->getArg(2), ctx)
                   .value_or(std::numeric_limits<int64_t>::max()) <=
               SizeOf(to->getType()->getPointeeType(), ctx);
  }

  // What was found in the body that `callee` has here, as `: ...`.
  std::string WhyNoRow(const FunctionDecl &callee) const {
    std::string why = prog_.WhyNoRow(callee);
    return why.empty() || why == absl::StrCat(NameOf(&callee),
                                              " has no body here")
               ? ""
               : absl::StrCat(" (", why, ")");
  }

  bool CheckExtCallStmt(const CallExpr *absl_nonnull call,
                        const FunctionDecl *absl_nonnull callee,
                        const CheckContext &cctx) {
    std::string_view name = NameOf(callee);
    if (IsByteCopyName(name)) {
      Refuse(cctx.where, absl::StrCat("byte copy ", name, " on tracked object",
                                      LocationText(call, cctx.ctx)));
      return false;
    }
    if (IsMemsetName(name)) {
      bool ok = call->getNumArgs() >= kMemsetMinArgs &&
                ConstantOf(call->getArg(1), cctx.ctx) == 0 &&
                ((types_.InfoOfType(
                            call->getArg(0)->IgnoreParenCasts()->getType())
                      .mask() &
                  config_.allow_zero_memset_roots) != 0 ||
                 StaysInPart(call, cctx.ctx));
      if (!ok) {
        Refuse(cctx.where, absl::StrCat("disallowed memset on tracked object",
                                        LocationText(call, cctx.ctx)));
      }
      return ok;
    }
    if (!config_.allowed_external_calls.contains(name) &&
        !prog_.IsKnown(*callee)) {
      Refuse(cctx.where,
             absl::StrCat("gives an object, or an address in one, to ", name,
                          " of ", prog_.FileOf(callee), " as ",
                          callee->getType().getAsString(),
                          ", which kernel_functions.cc does not have; read its "
                          "source and add a row",
                           WhyNoRow(*callee),
                          LocationText(call, cctx.ctx)));
      return false;
    }
    if (const KernelFunction *row = prog_.RowOf(*callee);
        row != nullptr && row->does == Handling::kWritesOver) {
      Refuse(cctx.where, absl::StrCat("lets ", name, " write over an object",
                                      LocationText(call, cctx.ctx)));
      return false;
    }
    if (IsFreeHelper(name) || IsErrPtrHelper(name) ||
        IsAllowedExternalCall(name) ||
        AllArgsAllowedForTypedExternal(call, callee)) {
      return true;
    }
    if (name == "_printk" && config_.allow_printk_roots != 0 &&
        absl::c_all_of(call->arguments(), [&](const Expr *absl_nonnull a) {
          QualType t = a->IgnoreParenCasts()->getType();
          return !types_.IsTracked(t) ||
                 (types_.InfoOfType(t).mask() & config_.allow_printk_roots) !=
                     0;
        })) {
      return true;
    }
    Refuse(cctx.where, absl::StrCat("unverified external call ", name,
                                    " on tracked object",
                                    LocationText(call, cctx.ctx)));
    return false;
  }

  // Whether `call` gives a tracked object to no parameter: what a function takes
  // by va_arg has the type that it says there.
  bool GivesToNoParameter(const CallExpr *absl_nonnull call) const {
    const auto *type = call->getCallee()
                           ->getType()
                           ->getPointeeType()
                           ->getAs<clang::FunctionProtoType>();
    unsigned named = type == nullptr ? 0 : type->getNumParams();
    for (unsigned i = named; i < call->getNumArgs(); ++i) {
      if (types_.IsTracked(call->getArg(i)->IgnoreParenCasts()->getType())) {
        return true;
      }
    }
    return false;
  }

  // Whether who may be called through `m` is checked elsewhere.
  bool IsFollowedCallOf(const MemberExpr &m) const {
    QualType base = m.getBase()->getType();
    return (types_.InfoOfType(base).has_cb_table &&
            (!base->isPointerType() ||
             base->getPointeeType().isConstQualified())) ||
           config_.calls_followed.contains(NameOfField(FieldOf(&m)));
  }

  bool CheckCallStmt(const CallExpr *absl_nonnull call,
                     const CheckContext &cctx) {
    const FunctionDecl *callee = call->getDirectCallee();
    if ((callee == nullptr || prog_.Ours(callee) != nullptr) &&
        GivesToNoParameter(call)) {
      Refuse(cctx.where, absl::StrCat("gives no parameter a tracked object",
                                      LocationText(call, cctx.ctx)));
      return false;
    }
    if (callee == nullptr) {
      const MemberExpr *m = MemberOf(call->getCallee()->IgnoreParenImpCasts());
      if (m != nullptr && IsFollowedCallOf(*m)) {
        return true;
      }
      if (config_.allow_typed_external_roots != 0 &&
          absl::c_all_of(call->arguments(), [&](const Expr *absl_nonnull a) {
            QualType t = a->IgnoreParenCasts()->getType();
            return !types_.IsTracked(t) ||
                   (t->isPointerType() &&
                    (types_.InfoOfType(t).val_mask &
                     config_.allow_typed_external_roots) != 0);
          })) {
        return true;
      }
      Refuse(cctx.where, absl::StrCat("indirect call on tracked object",
                                      LocationText(call, cctx.ctx)));
      return false;
    }
    return prog_.Ours(callee) != nullptr ||
           CheckExtCallStmt(call, callee, cctx);
  }

  bool CheckTrackedStmt(const Stmt *absl_nonnull s, const CheckContext &cctx,
                        const ParentMap &parent) {
    // Refuse-by-default switch over Clang StmtClass (Point 5).
    switch (s->getStmtClass()) {
      case Stmt::ParenExprClass:
      case Stmt::ImplicitValueInitExprClass:
      case Stmt::InitListExprClass:
        return true;
      case Stmt::OffsetOfExprClass:
        if (config_.allow_offsetof) {
          return true;
        }
        Refuse(cctx.where, absl::StrCat("unsupported C form OffsetOfExpr on "
                                        "tracked object",
                                        LocationText(s, cctx.ctx)));
        return false;
      case Stmt::DeclStmtClass:
        return CheckDeclStmt(llvm::cast<DeclStmt>(s), cctx);
      case Stmt::ReturnStmtClass:
        return CheckReturnStmt(llvm::cast<ReturnStmt>(s), cctx);
      case Stmt::DeclRefExprClass:
        return CheckDeclRefStmt(llvm::cast<DeclRefExpr>(s), cctx, parent);
      case Stmt::MemberExprClass:
        return CheckMemberStmt(llvm::cast<MemberExpr>(s), cctx);
      case Stmt::ImplicitCastExprClass:
      case Stmt::CStyleCastExprClass:
        return CheckCastStmt(llvm::cast<CastExpr>(s), cctx, parent);
      case Stmt::UnaryOperatorClass:
        return CheckUnaryStmt(llvm::cast<UnaryOperator>(s), cctx);
      case Stmt::BinaryOperatorClass:
        return CheckBinaryStmt(llvm::cast<BinaryOperator>(s), cctx);
      case Stmt::ConditionalOperatorClass:
        return CheckConditionalStmt(llvm::cast<ConditionalOperator>(s), cctx);
      case Stmt::StmtExprClass:
        if (config_.allow_checked_stmt_expr ||
            Excused(s, ExcuseRule::kStatementExpr)) {
          return true;
        }
        Refuse(cctx.where,
               absl::StrCat("disallowed statement expression on tracked type",
                            LocationText(s, cctx.ctx)));
        return false;
      case Stmt::CallExprClass:
        return CheckErrorCall(llvm::cast<CallExpr>(s), cctx, parent) &&
               CheckCallStmt(llvm::cast<CallExpr>(s), cctx);
      default:
        Refuse(cctx.where, absl::StrCat("unsupported C form ",
                                        s->getStmtClassName(),
                                        " on tracked object",
                                        LocationAndNodeSource(s, cctx.ctx)));
        return false;
    }
  }

  bool CheckAsmStmt(const GCCAsmStmt *absl_nonnull asm_stmt,
                    const FuseFunction &f) {
    auto has_tracked = [&](auto range) {
      return absl::c_any_of(range, [&](const Expr *absl_nonnull op) {
        return types_.IsTracked(op->getType());
      });
    };
    if (has_tracked(asm_stmt->inputs()) || has_tracked(asm_stmt->outputs())) {
      Refuse(f.where, absl::StrCat("inline assembly on tracked object",
                                   LocationText(asm_stmt,
                                                f.decl->getASTContext())));
      return false;
    }
    return true;
  }

  void RecordCallerCbParams(const CallExpr *absl_nonnull call,
                            const FuseFunction &caller) {
    if (!config_.allow_cb_void_params) {
      return;
    }
    const FunctionDecl *cf = call->getDirectCallee();
    if (cf == nullptr || prog_.Ours(cf) != nullptr ||
        !config_.caller_defs.contains(NameOf(cf))) {
      return;
    }
    for (const Expr *a : call->arguments()) {
      const auto *ref =
          llvm::dyn_cast<DeclRefExpr>(a->IgnoreParenCasts());
      const auto *fn =
          ref == nullptr ? nullptr : llvm::dyn_cast<FunctionDecl>(ref->getDecl());
      if (const FuseFunction *cb = fn == nullptr ? nullptr : prog_.Ours(fn);
          cb != nullptr) {
        RecordCbParamStore(call, *cb, caller);
      }
    }
  }

  // Of a call in `f`, whether it is given an object or not.
  void CheckAnyCall(const CallExpr *absl_nonnull call, const FuseFunction &f) {
    if (const FunctionDecl *callee = call->getDirectCallee();
        callee != nullptr && prog_.IsImpostor(*callee)) {
      Refuse(f.where,
             absl::StrCat("calls ", NameOf(callee), " of ",
                          prog_.FileOf(callee), " as ",
                          callee->getType().getAsString(),
                          ", which is not that of kernel_functions.cc",
                          LocationText(call, f.decl->getASTContext())));
    }
    RecordCallerCbParams(call, f);
    if (const FuseFunction *callee = prog_.Ours(call->getDirectCallee());
        callee != nullptr && config_.allow_cb_void_params) {
      RecordCbParamStore(call, *callee, f);
    }
  }

  bool CheckStmtInFunction(const Stmt *absl_nonnull s, const FuseFunction &f,
                           const ParentMap &parent) {
    if (const auto *asm_stmt = llvm::dyn_cast<GCCAsmStmt>(s)) {
      return CheckAsmStmt(asm_stmt, f);
    }
    RecordOpaqueStoreStmt(s, f.where, &f, f.decl->getASTContext());
    if (llvm::isa<clang::VAArgExpr>(s)) {
      Refuse(f.where, absl::StrCat("takes an argument that has no parameter",
                                   LocationText(s, f.decl->getASTContext())));
    }
    if (const auto *m = llvm::dyn_cast<MemberExpr>(s)) {
      const FieldDecl *fd = FieldOf(m);
      std::string slot = NameOfField(fd);
      if (IsOpaqueSlotField(slot, fd->getType())) {
        CheckOpaqueReadUse(m, slot, f, parent,
                           types_.IsTracked(m->getBase()->getType()));
      }
    }
    if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
      CheckAnyCall(call, f);
    }
    if (config_.check_domain_stmt.has_value()) {
      if (std::string why = (*config_.check_domain_stmt)(s, f); !why.empty()) {
        Refuse(f.where, why);
        return false;
      }
    }
    CheckContext cctx{.where = f.where,
                      .ctx = f.decl->getASTContext(),
                      .fn = &f,
                      .in_cb_table_init = false};
    return CheckOwnFunctionCast(s, cctx) &&
           CheckPartAddress(s, cctx, parent) && CheckUnionStmt(s, cctx) &&
           (!StmtTouchesTracked(s) || CheckTrackedStmt(s, cctx, parent));
  }

  void CheckFunction(const FuseFunction &f) {
    if (OnlyReads(f.decl->getBody()->getBeginLoc(), f.decl->getASTContext()) ||
        RefuseSignature(f)) {
      return;
    }
    const ParentMap &parents = parents_.at(&f);
    excuses_.clear();
    CollectIdioms(f, parents);
    for (const Stmt *s : f.stmts) {
      if (!CheckStmtInFunction(s, f, parents)) {
        return;
      }
    }
  }

  // ---- Opaque slot consistency & disjoint file_operations ----

  void CollectFopTableCallbacks(
      const VarDecl *absl_nonnull v,
      const absl::flat_hash_set<const FuseFunction *> &fop_readers,
      absl::flat_hash_set<const FuseFunction *> &disjoint_roots,
      absl::flat_hash_set<const FuseFunction *> &non_disjoint_roots) const {
    std::vector<const FuseFunction *> cbs;
    Statements st;
    st.TraverseStmt(const_cast<Expr *>(v->getInit()));
    bool table_reads_tracked = false;
    for (const Stmt *s : st.all) {
      const auto *ref = llvm::dyn_cast<DeclRefExpr>(s);
      const auto *fn = ref == nullptr
                           ? nullptr
                           : llvm::dyn_cast<FunctionDecl>(ref->getDecl());
      const FuseFunction *ff = prog_.Ours(fn);
      if (ff == nullptr) {
        continue;
      }
      cbs.push_back(ff);
      table_reads_tracked |= absl::c_any_of(
          prog_.LedToBy(*ff), [&](const FuseFunction *absl_nonnull r) {
            return fop_readers.contains(r);
          });
    }
    for (const FuseFunction *cb : cbs) {
      if (table_reads_tracked) {
        non_disjoint_roots.insert(cb);
      } else if (!cb->decl->isExternallyVisible()) {
        disjoint_roots.insert(cb);
      }
    }
  }

  absl::flat_hash_set<const FuseFunction *> ExpandReachable(
      const absl::flat_hash_set<const FuseFunction *> &roots,
      bool static_only) const {
    absl::flat_hash_set<const FuseFunction *> out;
    for (const auto &fp : prog_.functions()) {
      if (!roots.contains(fp.get())) {
        continue;
      }
      for (const FuseFunction *r : prog_.LedToBy(*fp)) {
        if (!static_only || !r->decl->isExternallyVisible()) {
          out.insert(r);
        }
      }
    }
    return out;
  }

  void ComputeDisjointFop(
      absl::flat_hash_set<const FuseFunction *> &disjoint_fop_only,
      absl::flat_hash_set<const FuseFunction *> &shared_or_called) const {
    auto it = opaque_readers_.find(kFilePrivateData);
    absl::flat_hash_set<const FuseFunction *> empty;
    const auto &fop_readers = it == opaque_readers_.end() ? empty : it->second;
    absl::flat_hash_set<const FuseFunction *> disjoint_roots;
    absl::flat_hash_set<const FuseFunction *> non_disjoint_roots;
    for (const VarDecl *v : prog_.variables()) {
      if (v->hasInit() && !IsDiscardedGlobal(v) &&
          IsRecord(v->getType(), "file_operations")) {
        CollectFopTableCallbacks(v, fop_readers, disjoint_roots,
                                 non_disjoint_roots);
      }
    }
    disjoint_fop_only = ExpandReachable(disjoint_roots, /*static_only=*/true);
    shared_or_called = ExpandReachable(non_disjoint_roots, /*static_only=*/false);
    for (const auto &fp : prog_.functions()) {
      if (disjoint_fop_only.contains(fp.get())) {
        continue;
      }
      for (const Stmt *s : fp->stmts) {
        if (const FuseFunction *c = prog_.Ours(CalleeOf(s)); c != nullptr) {
          shared_or_called.insert(c);
        }
      }
    }
  }

  void CheckOpaqueReads() {
    for (const auto &[slot, read_types] : res_.opaque_reads) {
      if (read_types.size() > 1) {
        Refuse("fs/fuse",
               absl::StrCat("opaque slot ", slot, " read as multiple types"));
      }
      bool has_store = absl::c_any_of(
          res_.opaque_stores,
          [&](const OpaqueStoreRecord &st) {
            return st.slot == slot && !st.is_null;
          });
      if (has_store) {
        continue;
      }
      if (slot.starts_with(kCbParamPrefix)) {
        Refuse(slot.substr(kCbParamPrefix.size()),
               "unverified void * parameter cast to tracked type");
        continue;
      }
      for (const FuseFunction *reader : opaque_readers_[slot]) {
        Refuse(reader->where,
               absl::StrCat("reads opaque slot ", slot, ", which none fills"));
      }
    }
  }

  void CheckSingleOpaqueStore(
      const OpaqueStoreRecord &st,
      const absl::flat_hash_set<const FuseFunction *> &disjoint_fop_only,
      const absl::flat_hash_set<const FuseFunction *> &shared_or_called) {
    if (st.is_null) {
      return;
    }
    auto it = res_.opaque_reads.find(st.slot);
    if (it == res_.opaque_reads.end() || it->second.size() != 1) {
      if (types_.IsTracked(st.rhs_type) &&
          !config_.opaque_slots.contains(st.slot) &&
          !st.slot.starts_with(kCbParamPrefix)) {
        Refuse(st.where, absl::StrCat("unverified tracked store into void * "
                                      "slot ",
                                      st.slot));
      }
      return;
    }
    if (st.slot == kFilePrivateData && disjoint_fop_only.contains(st.fn) &&
        !shared_or_called.contains(st.fn)) {
      return;
    }
    const RecordDecl *rr =
        st.rhs_type->isPointerType()
            ? st.rhs_type->getPointeeType()->getAsRecordDecl()
            : nullptr;
    if (rr == nullptr || RecordKey(rr) != *it->second.begin()) {
      Refuse(st.where,
             absl::StrCat("incompatible store into opaque slot ", st.slot));
    }
  }

  void CheckOpaqueStores(
      const absl::flat_hash_set<const FuseFunction *> &disjoint_fop_only,
      const absl::flat_hash_set<const FuseFunction *> &shared_or_called) {
    for (const OpaqueStoreRecord &st : res_.opaque_stores) {
      CheckSingleOpaqueStore(st, disjoint_fop_only, shared_or_called);
    }
  }

  void CheckRawOpaqueReads(
      const absl::flat_hash_set<const FuseFunction *> &disjoint_fop_only,
      const absl::flat_hash_set<const FuseFunction *> &shared_or_called) {
    for (const RawOpaqueRead &r : raw_opaque_reads_) {
      if (!res_.opaque_reads.contains(r.slot) &&
          (r.as_other || !config_.opaque_slots.contains(r.slot)) &&
          !tracked_stored_slots_.contains(r.slot)) {
        continue;
      }
      if (r.slot == kFilePrivateData && disjoint_fop_only.contains(r.fn) &&
          !shared_or_called.contains(r.fn)) {
        continue;
      }
      Refuse(r.where, r.reason);
    }
  }

  // Whether `ref` names a function where it is called, or where a function of
  // others that calls back is given it: RecordCallerCbParams notes with what.
  bool IsCalledOrCallsBack(const DeclRefExpr *absl_nonnull ref,
                           const ParentMap &parent) const {
    const auto *call = llvm::dyn_cast<CallExpr>(ParentPast(ref, parent));
    if (call == nullptr) {
      return false;
    }
    const FunctionDecl *callee = call->getDirectCallee();
    return call->getCallee()->IgnoreParenImpCasts() == ref ||
           (callee != nullptr && prog_.Ours(callee) == nullptr &&
            config_.caller_defs.contains(NameOf(callee)));
  }

  // Whether `fn` takes an object from a `void *` parameter, so that each who
  // calls it has to be known.
  bool ReadsCbParam(const FuseFunction *absl_nullable fn) const {
    return fn != nullptr &&
           res_.opaque_reads.contains(absl::StrCat(kCbParamPrefix, fn->where));
  }

  void CheckCbParamCallers() {
    auto check = [&](const Stmt *absl_nonnull s, std::string_view where,
                     const ParentMap *absl_nullable parent) {
      const auto *ref = llvm::dyn_cast<DeclRefExpr>(s);
      const auto *fn =
          ref == nullptr ? nullptr : llvm::dyn_cast<FunctionDecl>(ref->getDecl());
      if (ReadsCbParam(prog_.Ours(fn)) &&
          (parent == nullptr || !IsCalledOrCallsBack(ref, *parent))) {
        Refuse(where, absl::StrCat("gives ", NameOf(fn),
                                   ", which takes an object from a void *, to "
                                   "one who is not known to call it with that"));
      }
    };
    for (const auto &fp : prog_.functions()) {
      for (const Stmt *s : fp->stmts) {
        check(s, fp->where, &parents_.at(fp.get()));
      }
    }
    for (const VarDecl *v : prog_.variables()) {
      if (!v->hasInit() || IsDiscardedGlobal(v)) {
        continue;
      }
      Statements st;
      st.TraverseStmt(const_cast<Expr *>(v->getInit()));
      for (const Stmt *s : st.all) {
        check(s, absl::StrCat(prog_.FileOf(v), ":", v->getName().str()),
              /*parent=*/nullptr);
      }
    }
  }

  void CheckOpaqueSlots() {
    CheckCbParamCallers();
    absl::flat_hash_set<const FuseFunction *> disjoint_fop_only;
    absl::flat_hash_set<const FuseFunction *> shared_or_called;
    ComputeDisjointFop(disjoint_fop_only, shared_or_called);
    CheckOpaqueReads();
    CheckOpaqueStores(disjoint_fop_only, shared_or_called);
    CheckRawOpaqueReads(disjoint_fop_only, shared_or_called);
  }

  // Whether `u`, which reaches the slot that a `void **` field points to, only
  // compares what is there or stores a pointer that is not tracked.
  bool IsSafeSlotDeref(const UnaryOperator *absl_nonnull u,
                       const ParentMap &parent) const {
    const Stmt *p = ParentPastL2R(u, parent);
    if (IsPtrComparisonParent(p, u)) {
      return true;
    }
    const auto *b = llvm::dyn_cast<BinaryOperator>(p);
    if (b == nullptr || b->getOpcode() != clang::BO_Assign ||
        b->getLHS()->IgnoreParenImpCasts() != u) {
      return false;
    }
    QualType rt = b->getRHS()->IgnoreParenCasts()->getType();
    return !types_.IsTracked(rt) && !IsVoidPtrType(rt);
  }

  // `m` is a `void **` field that has the address of an opaque slot: it is
  // filled, compared, or followed on the spot, and goes nowhere else.
  void CheckVoidPtrPtrUse(const MemberExpr *absl_nonnull m,
                          const FuseFunction &f, const ParentMap &parent) {
    const Stmt *p = ParentPastL2R(m, parent);
    const auto *b = llvm::dyn_cast<BinaryOperator>(p);
    const auto *u = llvm::dyn_cast<UnaryOperator>(p);
    bool filled = b != nullptr && b->getOpcode() == clang::BO_Assign &&
                  b->getLHS()->IgnoreParens() == m;
    bool followed = u != nullptr && u->getOpcode() == clang::UO_Deref;
    if (filled || (!followed && IsPtrComparisonParent(p, m)) ||
        (followed && IsSafeSlotDeref(u, parent))) {
      return;
    }
    Refuse(f.where,
           absl::StrCat(followed ? "unsafe dereference" : "unsafe use",
                        " of opaque slot pointer ", NameOfField(FieldOf(m)),
                        LocationText(m, f.decl->getASTContext())));
  }

  void CheckVoidPtrPtrTargets() {
    if (void_ptr_ptr_fields_.empty()) {
      return;
    }
    for (const auto &fp : prog_.functions()) {
      for (const Stmt *s : fp->stmts) {
        if (const auto *m = llvm::dyn_cast<MemberExpr>(s);
            m != nullptr &&
            void_ptr_ptr_fields_.contains(NameOfField(FieldOf(m)))) {
          CheckVoidPtrPtrUse(m, *fp, parents_.at(fp.get()));
        }
      }
    }
  }

  // Whether what `use` gives the value to is an `fl_owner_t` too, by its name.
  bool IsGivenToAnOwner(const ValueUse &use, const FuseFunction &f) const {
    if (const FieldDecl *field = FieldGiven(use)) {
      return IsFlOwnerTypedef(field->getType());
    }
    if (llvm::isa<ReturnStmt>(use.at)) {
      return IsFlOwnerTypedef(f.decl->getReturnType());
    }
    if (const auto *call = llvm::dyn_cast<CallExpr>(use.at)) {
      const FunctionDecl *callee = call->getDirectCallee();
      auto i = static_cast<unsigned>(
          std::find(call->arg_begin(), call->arg_end(), use.value) -
          call->arg_begin());
      return callee != nullptr && i < callee->getNumParams() &&
             IsFlOwnerTypedef(callee->getParamDecl(i)->getType());
    }
    std::vector<const VarDecl *> to = VariablesGiven(use, prog_);
    return !to.empty() && IsFlOwnerTypedef(to.front()->getType());
  }

  // Whether `use` of an `fl_owner_t` only compares it, makes a number of it or
  // gives it to another.
  bool IsOwnerKept(const ValueUse &use, const FuseFunction &f) const {
    if (IsPtrComparisonParent(use.at, use.value)) {
      return true;
    }
    if (const auto *cast = llvm::dyn_cast<CastExpr>(use.at)) {
      return cast->getCastKind() == clang::CK_PointerToIntegral ||
             cast->getCastKind() == clang::CK_ToVoid;
    }
    const auto *bin = llvm::dyn_cast<BinaryOperator>(use.at);
    bool filled = bin != nullptr && bin->getOpcode() == clang::BO_Assign &&
                  bin->getLHS() == use.value;
    return filled || llvm::isa<clang::CompoundStmt>(use.at) ||
           IsGivenToAnOwner(use, f);
  }

  // Once an object is cast to `fl_owner_t`, which says whose a lock is, each
  // value of that type in fs/fuse may be one: it goes to no other pointer.
  void CheckFlOwnerStmt(const Stmt *absl_nonnull s, const FuseFunction &f) {
    const auto *e = llvm::dyn_cast<Expr>(s);
    // The text of a static assertion has no type.
    if (e == nullptr || e->getType().isNull() ||
        !IsFlOwnerTypedef(e->getType())) {
      return;
    }
    ValueUse use = UseOf(e, parents_.at(&f));
    if (!IsOwnerKept(use, f)) {
      Refuse(f.where, absl::StrCat("fl_owner_t goes to another type",
                                   LocationText(e, f.decl->getASTContext())));
    }
  }

  // A function that makes a number of an fl_owner_t makes no pointer of a
  // number.
  void CheckOwnerNumbers(const FuseFunction &f) {
    bool has_number = absl::c_any_of(f.stmts, [](const Stmt *absl_nonnull s) {
      const auto *cast = llvm::dyn_cast<CastExpr>(s);
      return cast != nullptr &&
             cast->getCastKind() == clang::CK_PointerToIntegral &&
             IsFlOwnerTypedef(cast->getSubExpr()->getType());
    });
    if (!has_number) {
      return;
    }
    for (const Stmt *s : f.stmts) {
      const auto *cast = llvm::dyn_cast<CastExpr>(s);
      if (cast != nullptr &&
          cast->getCastKind() == clang::CK_IntegralToPointer) {
        Refuse(f.where,
               absl::StrCat(
                   "makes a pointer of a number",
                   LocationAndNodeSource(cast, f.decl->getASTContext())));
      }
    }
  }

  void CheckFlOwnerOpaqueUse() {
    if (!used_fl_owner_cast_) {
      return;
    }
    for (const auto &fp : prog_.functions()) {
      CheckOwnerNumbers(*fp);
      for (const Stmt *s : fp->stmts) {
        CheckFlOwnerStmt(s, *fp);
      }
    }
  }

  const FuseProgram &prog_;
  const TrackedTypes &types_;
  const SyntaxGateConfig &config_;
  SyntaxGateResult res_;
  // What FindSizedParameters finds.
  absl::flat_hash_map<const FuseFunction *, SizedParameter> sized_;
  absl::flat_hash_map<std::string, absl::flat_hash_set<const FuseFunction *>>
      opaque_readers_;
  absl::flat_hash_set<std::string> tracked_stored_slots_;
  std::vector<RawOpaqueRead> raw_opaque_reads_;
  absl::flat_hash_set<std::string> void_ptr_ptr_fields_;
  bool used_fl_owner_cast_ = false;
  absl::flat_hash_set<std::pair<const Stmt *, ExcuseRule>> excuses_;
  absl::flat_hash_map<const FuseFunction *, ParentMap> parents_;
  // Each container_of that gives no tracked object, with what it is taken from.
  absl::flat_hash_map<const Stmt *, const Expr *> containers_;
  // The variables that may hold an address of a part of a tracked object, with
  // the member that it is in.
  absl::flat_hash_map<const VarDecl *, PartAddress> part_vars_;
  // The same of the fields of fs/fuse's own, by their names.
  absl::flat_hash_map<std::string, PartAddress> part_fields_;
};

}  // namespace

// ---- Basic AST and type helpers ----

std::string LocationText(const Stmt *absl_nonnull s, const ASTContext &ctx) {
  const clang::SourceManager &sm = ctx.getSourceManager();
  clang::SourceLocation loc = sm.getExpansionLoc(s->getBeginLoc());
  return absl::StrCat(":", sm.getSpellingLineNumber(loc));
}

bool IsNullExpr(const Expr *absl_nonnull e, const ASTContext &ctx) {
  if (llvm::isa<clang::ImplicitValueInitExpr>(e->IgnoreParenImpCasts())) {
    return true;
  }
  if (const auto *c = llvm::dyn_cast<CastExpr>(e->IgnoreParens());
      c != nullptr && c->getCastKind() == clang::CK_NullToPointer) {
    return true;
  }
  return ConstantOf(e->IgnoreParenCasts(), ctx) == 0;
}

bool IsPtrComparisonParent(const Stmt *absl_nonnull p,
                           const Expr *absl_nonnull e) {
  if (const auto *u = llvm::dyn_cast<UnaryOperator>(p)) {
    return u->getOpcode() == clang::UO_LNot;
  }
  if (const auto *b = llvm::dyn_cast<BinaryOperator>(p)) {
    return b->getOpcode() == clang::BO_EQ || b->getOpcode() == clang::BO_NE ||
           b->getOpcode() == clang::BO_LAnd || b->getOpcode() == clang::BO_LOr;
  }
  if (const auto *c = llvm::dyn_cast<CastExpr>(p)) {
    return c->getCastKind() == clang::CK_PointerToBoolean;
  }
  if (const auto *c = llvm::dyn_cast<ConditionalOperator>(p)) {
    return c->getCond()->IgnoreParenImpCasts() == e->IgnoreParenImpCasts();
  }
  return llvm::isa<clang::IfStmt, clang::WhileStmt>(p);
}

bool IsVoidPtrType(QualType t) {
  QualType c = t.getCanonicalType();
  return c->isPointerType() && c->getPointeeType()->isVoidType();
}

bool IsByteCopyName(std::string_view name) {
  return absl::EndsWith(name, "memcpy") || absl::EndsWith(name, "memmove");
}

bool IsMemsetName(std::string_view name) {
  return absl::EndsWith(name, "memset");
}

bool IsDiscardedGlobal(const VarDecl *absl_nonnull v) {
  const auto *sec = v->getAttr<clang::SectionAttr>();
  return sec != nullptr && sec->getName().starts_with(".discard.");
}

QualType UnwrapType(QualType t) {
  while (!t.isNull()) {
    t = t.getCanonicalType().getUnqualifiedType();
    if (t->isPointerType()) {
      t = t->getPointeeType();
    } else if (const auto *at =
                   llvm::dyn_cast<clang::ArrayType>(t.getTypePtr())) {
      t = at->getElementType();
    } else if (const auto *atom =
                   llvm::dyn_cast<clang::AtomicType>(t.getTypePtr())) {
      t = atom->getValueType();
    } else {
      break;
    }
  }
  return t;
}

const RecordDecl *absl_nonnull CanonicalRecord(
    const RecordDecl *absl_nonnull r) {
  return r->getDefinition() != nullptr
             ? r->getDefinition()
             : llvm::cast<RecordDecl>(r->getCanonicalDecl());
}

std::string RecordKey(const RecordDecl *absl_nonnull r) {
  const RecordDecl *c = CanonicalRecord(r);
  if (c->getIdentifier() != nullptr) {
    return c->getNameAsString();
  }
  return absl::StrCat("<anon@", reinterpret_cast<std::uintptr_t>(c), ">");
}

bool ParentCollector::TraverseStmt(const Stmt *absl_nullable s) {
  if (s == nullptr) {
    return true;
  }
  if (!stack_.empty()) {
    parent.try_emplace(s, stack_.back());
  }
  stack_.push_back(s);
  bool ok = WholeTreeVisitor::TraverseStmt(s);
  stack_.pop_back();
  return ok;
}

const Stmt *absl_nonnull ParentPast(const Stmt *absl_nonnull s,
                                    const ParentMap &parent) {
  return ParentPastImpl(s, parent, /*skip_all_imp_casts=*/true);
}

// ---- TrackedTypes ----

TrackedTypes TrackedTypes::Build(std::span<ASTContext *const> units,
                                 std::span<const RootTypeSpec> roots) {
  TrackedTypes out;
  out.roots_.assign(roots.begin(), roots.end());
  RecordCollector collector;
  for (ASTContext *u : units) {
    collector.TraverseDecl(u->getTranslationUnitDecl());
  }
  out.all_records_ = std::move(collector.records);
  uint32_t ptr_root_mask = 0;
  uint32_t cb_root_mask = 0;
  for (size_t i = 0; i < out.roots_.size(); ++i) {
    uint32_t bit = uint32_t{1} << static_cast<unsigned>(i);
    if (out.roots_[i].track_pointers) {
      ptr_root_mask |= bit;
    }
    if (out.roots_[i].track_cb_tables) {
      cb_root_mask |= bit;
    }
  }
  SeedRootMasks(out.all_records_, out.roots_, out.records_);
  CloseTrackedRecords(out.all_records_, out.roots_, ptr_root_mask, cb_root_mask,
                      out.records_);
  return out;
}

TrackedTypeInfo TrackedTypes::InfoOfRecord(
    const RecordDecl *absl_nullable r) const {
  return LookupRecord(records_, r);
}

TrackedTypeInfo TrackedTypes::InfoOfType(QualType t) const {
  QualType u = UnwrapType(t);
  return u.isNull() ? TrackedTypeInfo{} : InfoOfRecord(u->getAsRecordDecl());
}

bool TrackedTypes::IsDirectRoot(QualType t, unsigned bit) const {
  return bit < roots_.size() && t->isPointerType() &&
         IsRecord(t->getPointeeType(), roots_[bit].name);
}

// ---- Canonical kernel idiom matchers ----

bool HasFieldAtOffset(const RecordDecl *absl_nonnull outer, int64_t target_off,
                      QualType inner_type, int64_t start_off) {
  QualType want = inner_type.getCanonicalType().getUnqualifiedType();
  std::vector<std::pair<const RecordDecl *, int64_t>> work = {
      {outer, start_off}};
  while (!work.empty()) {
    auto [cur, base_off] = work.back();
    work.pop_back();
    for (const FieldDecl *f : cur->getDefinition()->fields()) {
      int64_t foff = base_off + OffsetOf(f);
      QualType ft = f->getType().getCanonicalType().getUnqualifiedType();
      if (foff == target_off && ft == want) {
        return true;
      }
      if (const auto *rt = ft->getAs<clang::RecordType>();
          rt != nullptr && foff <= target_off) {
        work.emplace_back(rt->getDecl(), foff);
      }
    }
  }
  return false;
}

namespace {

bool IsByteScalePtr(QualType t) {
  QualType c = t.getCanonicalType();
  return c->isPointerType() && (c->getPointeeType()->isCharType() ||
                                c->getPointeeType()->isVoidType());
}

const VarDecl *absl_nullable DeclaredVarIn(const StmtExpr *absl_nonnull se,
                                           const VarDecl *absl_nullable v,
                                           const DeclStmt *absl_nullable &ds_out) {
  if (v == nullptr) {
    return nullptr;
  }
  for (const Stmt *st : se->getSubStmt()->body()) {
    const auto *ds = llvm::dyn_cast<DeclStmt>(st);
    if (ds != nullptr && ds->isSingleDecl() && ds->getSingleDecl() == v) {
      ds_out = ds;
      return v;
    }
  }
  return nullptr;
}

const MemberExpr *absl_nullable MatchListNextExpr(
    const Expr *absl_nonnull init, const ASTContext &ctx) {
  const Expr *u = init->IgnoreParenImpCasts();
  const MemberExpr *m = MemberOf(u);
  if (const auto *se = llvm::dyn_cast<StmtExpr>(u)) {
    std::optional<VolatileAccess> read =
        MatchReadOnceMember(se, ctx, /*require_void_ptr=*/false);
    m = read.has_value() ? read->slot : nullptr;
  }
  return m != nullptr && NameOfField(FieldOf(m)) == "list_head.next" ? m
                                                                     : nullptr;
}

const Expr *absl_nonnull StripUnaryPlus(const Expr *absl_nonnull e) {
  const Expr *u = e->IgnoreParenCasts();
  for (const auto *un = llvm::dyn_cast<UnaryOperator>(u);
       un != nullptr && un->getOpcode() == clang::UO_Plus;
       un = llvm::dyn_cast<UnaryOperator>(u)) {
    u = un->getSubExpr()->IgnoreParenCasts();
  }
  return u;
}

const Expr *absl_nullable UnwrapAssumeAligned(const Expr *absl_nonnull e,
                                              const ASTContext &ctx,
                                              const FuseProgram &prog,
                                              const TrackedTypes &types) {
  const Expr *cur = e->IgnoreParenCasts();
  while (const auto *call = llvm::dyn_cast<CallExpr>(cur)) {
    const FunctionDecl *cf = call->getDirectCallee();
    if (cf == nullptr || cf->getBuiltinID() == 0 ||
        NameOf(cf) != "__builtin_assume_aligned") {
      break;
    }
    for (unsigned i = 1; i < call->getNumArgs(); ++i) {
      const Expr *a = call->getArg(i);
      if (types.IsTracked(a->IgnoreParenCasts()->getType()) ||
          IdiomHasForeignEffect(a, ctx, {},
                                [&](const CallExpr *absl_nonnull c) {
                                  return IsAllocHelperCall(c, prog);
                                })) {
        return nullptr;
      }
    }
    cur = call->getArg(0)->IgnoreParenCasts();
  }
  return cur;
}

bool IsAllocTagSaveAssign(const BinaryOperator *absl_nonnull bin,
                          const ASTContext &ctx, const FuseProgram &prog) {
  const VarDecl *lhs_v = NamedVariable(bin->getLHS());
  if (lhs_v == nullptr || lhs_v->hasGlobalStorage() ||
      !lhs_v->getType()->isPointerType() ||
      !IsRecord(lhs_v->getType()->getPointeeType(), "alloc_tag")) {
    return false;
  }
  // `include/linux/sched.h`: `#define alloc_tag_save(_tag) NULL` when
  // CONFIG_MEM_ALLOC_PROFILING is disabled.
  if (IsNullExpr(bin->getRHS(), ctx)) {
    return true;
  }
  const auto *call = llvm::dyn_cast<CallExpr>(bin->getRHS()->IgnoreParenCasts());
  const FunctionDecl *cf = call == nullptr ? nullptr : call->getDirectCallee();
  return cf != nullptr && prog.Ours(cf) == nullptr &&
         NameOf(cf) == "alloc_tag_save" &&
         !IdiomHasForeignEffect(bin->getRHS(), ctx, {},
                                [&](const CallExpr *absl_nonnull c) {
                                  return IsAllocHelperCall(c, prog);
                                });
}

bool CheckAllocBranchStmt(const Stmt *absl_nonnull st,
                          const VarDecl *absl_nonnull res_var,
                          const ASTContext &ctx, const FuseProgram &prog,
                          const Expr *absl_nullable &rhs) {
  if (const auto *b = llvm::dyn_cast<BinaryOperator>(st);
      b != nullptr && b->getOpcode() == clang::BO_Assign) {
    if (NamedVariable(b->getLHS()) == res_var) {
      if (rhs != nullptr) {
        return false;
      }
      rhs = b->getRHS();
      return true;
    }
    return IsAllocTagSaveAssign(b, ctx, prog);
  }
  return !IdiomHasForeignEffect(
      st, ctx, {}, [&](const CallExpr *absl_nonnull c) {
        return IsAllocHelperCall(c, prog);
      });
}

const Expr *absl_nullable ExtractAllocBranchRhs(const Stmt *absl_nonnull branch,
                                                const VarDecl *absl_nonnull res_var,
                                                const ASTContext &ctx,
                                                const FuseProgram &prog) {
  std::vector<const Stmt *> stmts;
  if (const auto *cs = llvm::dyn_cast<clang::CompoundStmt>(branch)) {
    stmts.assign(cs->body_begin(), cs->body_end());
  } else {
    stmts.push_back(branch);
  }
  const Expr *rhs = nullptr;
  bool ok = absl::c_all_of(stmts, [&](const Stmt *absl_nonnull st) {
    return CheckAllocBranchStmt(st, res_var, ctx, prog, rhs);
  });
  return ok ? rhs : nullptr;
}

bool OtherStmtsPure(const StmtExpr *absl_nonnull se,
                    const Stmt *absl_nullable skip1,
                    const Stmt *absl_nullable skip2, const FuseProgram &prog,
                    const ASTContext &ctx) {
  return absl::c_all_of(
      se->getSubStmt()->body(), [&](const Stmt *absl_nonnull st) {
        return st == skip1 || st == skip2 ||
               !IdiomHasForeignEffect(
                   st, ctx, {}, [&](const CallExpr *absl_nonnull c) {
                     return IsAllocHelperCall(c, prog);
                   });
      });
}

bool ExpandAllocIfStmt(const StmtExpr *absl_nonnull se,
                       const VarDecl *absl_nonnull res_var,
                       const DeclStmt *absl_nonnull res_ds,
                       const Expr *absl_nonnull last, const FuseProgram &prog,
                       const ASTContext &ctx,
                       std::vector<const Expr *> &work) {
  const clang::IfStmt *ifs = nullptr;
  for (const Stmt *st : se->getSubStmt()->body()) {
    if (st == last || st == res_ds) {
      continue;
    }
    if (const auto *i = llvm::dyn_cast<clang::IfStmt>(st);
        i != nullptr && ifs == nullptr) {
      ifs = i;
      continue;
    }
    if (IdiomHasForeignEffect(
            st, ctx, {}, [&](const CallExpr *absl_nonnull c) {
              return IsAllocHelperCall(c, prog);
            })) {
      return false;
    }
  }
  if (ifs == nullptr || ifs->getElse() == nullptr ||
      IdiomHasForeignEffect(
          ifs->getCond(), ctx, {}, [&](const CallExpr *absl_nonnull c) {
            return IsAllocHelperCall(c, prog);
          })) {
    return false;
  }
  const Expr *t_rhs = ExtractAllocBranchRhs(ifs->getThen(), res_var, ctx, prog);
  const Expr *e_rhs = ExtractAllocBranchRhs(ifs->getElse(), res_var, ctx, prog);
  if (t_rhs == nullptr || e_rhs == nullptr) {
    return false;
  }
  work.push_back(t_rhs);
  work.push_back(e_rhs);
  return true;
}

bool ExpandAllocStmtExpr(const StmtExpr *absl_nonnull se,
                         const FuseProgram &prog, const ASTContext &ctx,
                         std::vector<const Expr *> &work) {
  const Expr *last = LastOf(se);
  if (last == nullptr || !last->getType()->isPointerType()) {
    return false;
  }
  const DeclStmt *res_ds = nullptr;
  const VarDecl *res_var = DeclaredVarIn(se, NamedVariable(last), res_ds);
  if (res_var == nullptr) {
    if (!OtherStmtsPure(se, last, nullptr, prog, ctx)) {
      return false;
    }
    work.push_back(last);
    return true;
  }
  if (res_var->hasInit()) {
    if (!OtherStmtsPure(se, last, res_ds, prog, ctx)) {
      return false;
    }
    work.push_back(res_var->getInit());
    return true;
  }
  return ExpandAllocIfStmt(se, res_var, res_ds, last, prog, ctx, work);
}

// `e` as a pointer less a constant number of bytes.
bool ParseContainerSub(const Expr *absl_nonnull e, const ASTContext &ctx,
                       const Expr *absl_nonnull &lhs_out, int64_t &off_out) {
  const auto *sub = llvm::dyn_cast<BinaryOperator>(StripPointerCasts(e));
  if (sub == nullptr || sub->getOpcode() != clang::BO_Sub ||
      !IsByteScalePtr(sub->getLHS()->getType())) {
    return false;
  }
  std::optional<int64_t> c = ConstantOf(sub->getRHS(), ctx);
  if (!c.has_value() || *c < 0) {
    return false;
  }
  lhs_out = sub->getLHS();
  off_out = *c;
  return true;
}

bool CollectListEntryDecls(const StmtExpr *absl_nonnull se,
                           const Expr *absl_nonnull last,
                           std::vector<const VarDecl *> &decls) {
  for (const Stmt *st : se->getSubStmt()->body()) {
    if (st == last) {
      continue;
    }
    const auto *ds = llvm::dyn_cast<DeclStmt>(st);
    const auto *vd = ds != nullptr && ds->isSingleDecl()
                         ? llvm::dyn_cast<VarDecl>(ds->getSingleDecl())
                         : nullptr;
    if (vd == nullptr || !vd->hasInit() || !vd->getType()->isPointerType() ||
        !IsRecord(vd->getType()->getPointeeType(), "list_head")) {
      return false;
    }
    decls.push_back(vd);
  }
  return !decls.empty() && decls.size() <= 2;
}

bool MatchesListEntryCond(const ConditionalOperator *absl_nonnull cond,
                          const VarDecl *absl_nonnull pos_var,
                          const VarDecl *absl_nonnull head_var) {
  const auto *cmp =
      llvm::dyn_cast<BinaryOperator>(cond->getCond()->IgnoreParenImpCasts());
  if (cmp == nullptr || cmp->getOpcode() != clang::BO_NE) {
    return false;
  }
  const VarDecl *cl = NamedVariable(cmp->getLHS());
  const VarDecl *cr = NamedVariable(cmp->getRHS());
  return (cl == pos_var && cr == head_var) ||
         (cl == head_var && cr == pos_var);
}

std::optional<bool> CheckAllocCallLeaf(const Expr *absl_nonnull cur,
                                       const FuseProgram &prog,
                                       const TrackedTypes &types,
                                       const ASTContext &ctx) {
  const auto *call = llvm::dyn_cast<CallExpr>(cur);
  const FunctionDecl *cf = call == nullptr ? nullptr : call->getDirectCallee();
  if (cf == nullptr) {
    return std::nullopt;
  }
  std::optional<bool> z = AllocCallZeroed(call, cf, prog, ctx);
  if (!z.has_value()) {
    return std::nullopt;
  }
  bool args_ok = absl::c_all_of(
      call->arguments(), [&](const Expr *absl_nonnull a) {
        return !types.IsTracked(a->IgnoreParenCasts()->getType()) &&
               !IdiomHasForeignEffect(
                   a, ctx, {}, [&](const CallExpr *absl_nonnull c) {
                     return IsAllocHelperCall(c, prog);
                   });
      });
  return args_ok ? z : std::nullopt;
}

// Whether a pointer to what `obj` names may be one to the field at `off` of an
// `outer`. The object is known as far out as `obj` names it: the members of one
// type at two offsets, and of an object with no `outer` around it, are told
// apart. What a pointer points into is not known, only its type.
bool MayBeInside(const Expr *absl_nonnull obj,
                 const RecordDecl *absl_nonnull outer, int64_t off) {
  const RecordDecl *want = CanonicalRecord(outer);
  int64_t at = 0;
  for (const MemberExpr *m = MemberOf(obj); m != nullptr;
       m = MemberOf(m->getBase())) {
    const FieldDecl *field = FieldOf(m);
    at += OffsetOf(field);
    const RecordDecl *around = CanonicalRecord(field->getParent());
    if (around == want) {
      return at == off;
    }
    if (!HasFieldAtOffset(outer, off - at,
                          around->getASTContext().getCanonicalTagType(around))) {
      return false;
    }
    if (m->isArrow()) {
      return true;
    }
  }
  // A variable or an element, and no `outer` on the way to it.
  return false;
}

// The object that `result` points to, `off` bytes before `src`; none when it
// has no field there of the type that `src` points to.
std::optional<ContainerOfInfo> ContainerAround(const Expr *absl_nonnull result,
                                               const Expr *absl_nonnull src,
                                               const Expr *absl_nonnull base,
                                               int64_t off) {
  QualType lt = result->getType().getCanonicalType();
  const RecordDecl *outer =
      lt->isPointerType() ? lt->getPointeeType()->getAsRecordDecl() : nullptr;
  QualType src_t = src->getType().getCanonicalType();
  if (outer == nullptr || outer->getDefinition() == nullptr ||
      !src_t->isPointerType() || IsByteScalePtr(src_t) ||
      !HasFieldAtOffset(outer, off, src_t->getPointeeType(), 0)) {
    return std::nullopt;
  }
  if (const Expr *obj = AddressedBy(src);
      obj != nullptr && !MayBeInside(obj, outer, off)) {
    return std::nullopt;
  }
  // What it is from points to bytes, so that a pointer to a record is a cast.
  const auto *cast = llvm::cast<CastExpr>(result->IgnoreParens());
  bool of_void = IsVoidPtrType(cast->getSubExpr()->getType());
  return ContainerOfInfo{.src_ptr = src,
                         .base = base,
                         .outer = outer,
                         .offset = off,
                         .cast = of_void ? cast : nullptr};
}

const CastExpr *absl_nullable MatchVolatileCbTableLhs(
    const Expr *absl_nonnull lhs) {
  const auto *deref = llvm::dyn_cast<UnaryOperator>(StripParenNoOp(lhs));
  if (deref == nullptr || deref->getOpcode() != clang::UO_Deref) {
    return nullptr;
  }
  const auto *cast =
      llvm::dyn_cast<CastExpr>(deref->getSubExpr()->IgnoreParens());
  if (cast == nullptr || cast->getCastKind() != clang::CK_NoOp ||
      !cast->getType()->getPointeeType().isVolatileQualified()) {
    return nullptr;
  }
  const Expr *inner = StripParenNoOp(cast->getSubExpr());
  if (const auto *addr = llvm::dyn_cast<UnaryOperator>(inner);
      addr != nullptr && addr->getOpcode() == clang::UO_AddrOf) {
    const Expr *obj = addr->getSubExpr()->IgnoreParens();
    return (MemberOf(obj) != nullptr || NamedVariable(obj) != nullptr) ? cast
                                                                      : nullptr;
  }
  return NamedVariable(inner) != nullptr ? cast : nullptr;
}

}  // namespace

std::optional<ContainerOfInfo> CanonicalContainerOf(const StmtExpr *absl_nonnull se,
                                                    const ASTContext &ctx) {
  const Expr *last = LastOf(se);
  if (last == nullptr) {
    return std::nullopt;
  }
  bool decls_only = absl::c_all_of(
      se->getSubStmt()->body(), [&](const Stmt *absl_nonnull st) {
        return st == last || llvm::isa<DeclStmt>(st);
      });
  if (!decls_only || IdiomHasForeignEffect(se, ctx, {}, NoOwnCall) ||
      HasDisallowedSubscript(se)) {
    return std::nullopt;
  }
  const Expr *lhs = last;
  int64_t off = 0;
  if (!ParseContainerSub(last, ctx, lhs, off)) {
    return std::nullopt;
  }
  return ContainerAround(last, ExtractMptrSrc(se, lhs), StripPointerCasts(lhs),
                         off);
}

std::optional<ContainerOfInfo> CanonicalDirectContainerOf(
    const CastExpr *absl_nonnull cast, const ASTContext &ctx) {
  const Expr *lhs = cast;
  int64_t off = 0;
  if (!ParseContainerSub(cast->getSubExpr(), ctx, lhs, off) ||
      IdiomHasForeignEffect(cast, ctx, {}, NoOwnCall)) {
    return std::nullopt;
  }
  const Expr *src = StripPointerCasts(lhs);
  return ContainerAround(cast, src, src, off);
}

std::optional<ContainerOfInfo> IsListFirstEntryOrNull(
    const StmtExpr *absl_nonnull se, const ASTContext &ctx) {
  const Expr *last = LastOf(se);
  const auto *cond =
      last == nullptr
          ? nullptr
          : llvm::dyn_cast<ConditionalOperator>(last->IgnoreParenCasts());
  if (cond == nullptr || !IsNullExpr(cond->getFalseExpr(), ctx)) {
    return std::nullopt;
  }
  const auto *inner_se =
      llvm::dyn_cast<StmtExpr>(cond->getTrueExpr()->IgnoreParenCasts());
  std::optional<ContainerOfInfo> co =
      inner_se == nullptr ? std::nullopt : CanonicalContainerOf(inner_se, ctx);
  std::vector<const VarDecl *> decls;
  if (!co.has_value() || !CollectListEntryDecls(se, last, decls)) {
    return std::nullopt;
  }
  const VarDecl *pos_var = decls.back();
  const MemberExpr *next_m = MatchListNextExpr(pos_var->getInit(), ctx);
  const VarDecl *head_var =
      next_m == nullptr ? nullptr : NamedVariable(next_m->getBase());
  if (head_var == nullptr || (decls.size() == 2 && head_var != decls[0]) ||
      !MatchesListEntryCond(cond, pos_var, head_var) ||
      NamedVariable(co->src_ptr) != pos_var) {
    return std::nullopt;
  }
  return IdiomHasForeignEffect(se, ctx, {}, NoOwnCall) ? std::nullopt : co;
}

bool PureBitOrHas(const Expr *absl_nonnull e, std::string_view bit_name,
                  bool &found, const ASTContext &ctx) {
  std::vector<const Expr *> stack = {e};
  while (!stack.empty()) {
    const Expr *u = StripUnaryPlus(stack.back());
    stack.pop_back();
    if (llvm::isa<clang::IntegerLiteral, DeclRefExpr>(u)) {
      continue;
    }
    const auto *bin = llvm::dyn_cast<BinaryOperator>(u);
    if (bin == nullptr) {
      return false;
    }
    if (bin->getOpcode() == clang::BO_Or) {
      stack.push_back(bin->getLHS());
      stack.push_back(bin->getRHS());
      continue;
    }
    if (bin->getOpcode() != clang::BO_Shl) {
      return false;
    }
    std::optional<int64_t> lv = ConstantOf(StripUnaryPlus(bin->getLHS()), ctx);
    const Expr *r = StripUnaryPlus(bin->getRHS());
    if (!lv.has_value() || !llvm::isa<clang::IntegerLiteral, DeclRefExpr>(r)) {
      return false;
    }
    if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(r);
        *lv == 1 && ref != nullptr &&
        std::string_view(ref->getDecl()->getName()) == bit_name) {
      found = true;
    }
  }
  return true;
}

std::optional<bool> AllocCallZeroed(const CallExpr *absl_nonnull call,
                                    const FunctionDecl *absl_nonnull callee,
                                    const FuseProgram &prog,
                                    const ASTContext &ctx) {
  if (prog.Ours(callee) != nullptr || !prog.Makes(*callee) ||
      !IsVoidPtrType(callee->getReturnType()) ||
      call->getNumArgs() < kAllocMinArgs) {
    return std::nullopt;
  }
  if (const CallExpr *made = prog.MadeIn(*callee)) {
    call = made;
    callee = made->getDirectCallee();
  }
  std::string_view name = NameOf(callee);
  constexpr std::array<std::string_view, 9> kZeroAllocs = {
      "kzalloc",        "kzalloc_noprof",           "_kzalloc_noprof",
      "kvzalloc",       "kvzalloc_noprof",          "kmem_cache_zalloc",
      "kmem_cache_zalloc_noprof", "kcalloc",        "kcalloc_noprof"};
  if (absl::c_linear_search(kZeroAllocs, name)) {
    if (absl::StartsWith(name, "kcalloc") &&
        call->getNumArgs() < kKcallocMinArgs) {
      return std::nullopt;
    }
    return true;
  }
  constexpr std::array<std::string_view, 6> kFlagPrefixes = {
      "kmem_cache_alloc", "kmalloc", "_kmalloc", "__kmalloc", "kvmalloc",
      "__kvmalloc"};
  if (!absl::c_any_of(kFlagPrefixes, [&](std::string_view p) {
        return absl::StartsWith(name, p);
      })) {
    return std::nullopt;
  }
  unsigned flag_idx =
      (absl::StrContains(name, "_array") && call->getNumArgs() >= kKcallocMinArgs)
          ? 2U
          : 1U;
  if (!call->getArg(flag_idx)->getType()->isIntegralOrEnumerationType()) {
    return std::nullopt;
  }
  bool has_zero = false;
  return PureBitOrHas(call->getArg(flag_idx), "___GFP_ZERO_BIT", has_zero,
                      ctx) &&
         has_zero;
}

std::optional<bool> AllocStmtExprZeroed(const StmtExpr *absl_nonnull se,
                                        const FuseProgram &prog,
                                        const TrackedTypes &types,
                                        const ASTContext &ctx) {
  if (HasDisallowedAllocDecl(se, types)) {
    return std::nullopt;
  }
  bool all_zeroed = true;
  std::vector<const Expr *> work = {se};
  while (!work.empty()) {
    const Expr *cur = UnwrapAssumeAligned(work.back(), ctx, prog, types);
    work.pop_back();
    if (cur == nullptr) {
      return std::nullopt;
    }
    if (const auto *cur_se = llvm::dyn_cast<StmtExpr>(cur)) {
      if (!ExpandAllocStmtExpr(cur_se, prog, ctx, work)) {
        return std::nullopt;
      }
      continue;
    }
    std::optional<bool> z = CheckAllocCallLeaf(cur, prog, types, ctx);
    if (!z.has_value()) {
      return std::nullopt;
    }
    all_zeroed &= *z;
  }
  return all_zeroed;
}

const CastExpr *absl_nullable WriteOnceConstCbTableCast(
    const Stmt *absl_nonnull root, const TrackedTypes &types,
    const ASTContext &ctx) {
  const auto *ds = llvm::dyn_cast<DoStmt>(root);
  if (ds == nullptr || ConstantOf(ds->getCond(), ctx) != 0) {
    return nullptr;
  }
  Statements st;
  st.TraverseStmt(const_cast<DoStmt *>(ds));
  const BinaryOperator *found = nullptr;
  const CastExpr *cast = nullptr;
  for (const Stmt *s : st.all) {
    const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
    if (assign == nullptr || !assign->isAssignmentOp()) {
      continue;
    }
    if (found != nullptr || assign->getOpcode() != clang::BO_Assign ||
        !types.InfoOfType(assign->getLHS()->getType()).has_cb_table ||
        !IsConstCbTableAssign(assign)) {
      return nullptr;
    }
    cast = MatchVolatileCbTableLhs(assign->getLHS());
    found = assign;
  }
  return IdiomHasForeignEffect(ds, ctx, {found}, NoOwnCall) ? nullptr : cast;
}

bool IsSafeListComma(const BinaryOperator *absl_nonnull bin,
                     const TrackedTypes &types) {
  if (bin->getOpcode() != clang::BO_Comma) {
    return false;
  }
  Statements st;
  st.TraverseStmt(const_cast<Expr *>(bin->getLHS()));
  bool lhs_untracked = absl::c_none_of(st.all, [&](const Stmt *absl_nonnull s) {
    const auto *e = llvm::dyn_cast<Expr>(s);
    return e != nullptr && types.IsTracked(e->getType());
  });
  if (lhs_untracked) {
    return true;
  }
  const auto *a = llvm::dyn_cast<BinaryOperator>(bin->getLHS()->IgnoreParens());
  const auto *b = llvm::dyn_cast<BinaryOperator>(bin->getRHS()->IgnoreParens());
  return a != nullptr && a->getOpcode() == clang::BO_Assign &&
         a->getLHS()->getType()->isPointerType() &&
         types.IsNonCbTracked(a->getLHS()->getType()) && b != nullptr &&
         (b->getOpcode() == clang::BO_Assign ||
          b->getOpcode() == clang::BO_NE || b->getOpcode() == clang::BO_EQ);
}

SyntaxGateResult RunSyntaxGate(const FuseProgram &prog,
                               const TrackedTypes &types,
                               const SyntaxGateConfig &config) {
  return GateRunner(prog, types, config).Run();
}

}  // namespace dcfs

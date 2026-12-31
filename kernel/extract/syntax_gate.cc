// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/syntax_gate.h"

#include <array>
#include <cstddef>
#include <cstdint>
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
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/SourceLocation.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/Lexer.h"
#include "kernel/extract/cfg_worklist.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "llvm/ADT/StringRef.h"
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

constexpr std::string_view kFilePrivateData = "file.private_data";
constexpr std::string_view kCbParamPrefix = "cb_param:";
// C11 7.24.6.1: memset(dest, ch, count) takes three arguments.
constexpr unsigned kMemsetMinArgs = 3;
// include/linux/slab.h: kmalloc(size, flags) takes two arguments.
constexpr unsigned kAllocMinArgs = 2;
// include/linux/slab.h: kcalloc(n, size, flags) takes three arguments.
constexpr unsigned kKcallocMinArgs = 3;

bool IsTraceEventMacroName(std::string_view macro) {
  constexpr std::array<std::string_view, 4> kMacros = {
      "TRACE_EVENT", "DEFINE_EVENT", "DECLARE_TRACE", "TRACE_EVENT_CONDITION"};
  return absl::c_linear_search(kMacros, macro);
}

bool IsErrPtrHelper(std::string_view name) {
  constexpr std::array<std::string_view, 6> kErr = {
      "IS_ERR",  "PTR_ERR",         "PTR_ERR_OR_ZERO",
      "ERR_PTR", "IS_ERR_OR_NULL", "ERR_CAST"};
  return absl::c_linear_search(kErr, name);
}

bool IsFreeHelper(std::string_view name) {
  return name == "kfree" || name == "kmem_cache_free";
}

std::string CollapseSource(std::string_view text) {
  std::string out;
  bool pending_space = false;
  for (char c : text) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
        c == '\v') {
      pending_space = !out.empty();
      continue;
    }
    if (pending_space) {
      out.push_back(' ');
      pending_space = false;
    }
    out.push_back(static_cast<char>(c));
  }
  return out;
}

// `:LINE` and the expansion source text of `s`, for a refusal whose fixture
// names the node.
std::string LocationAndNodeSource(const Stmt *absl_nonnull s,
                                  const ASTContext &ctx) {
  std::string loc = LocationText(s, ctx);
  const clang::SourceManager &sm = ctx.getSourceManager();
  bool invalid = false;
  llvm::StringRef text = clang::Lexer::getSourceText(
      sm.getExpansionRange(s->getSourceRange()), sm, ctx.getLangOpts(),
      &invalid);
  if (invalid || text.empty()) {
    return loc;
  }
  std::string src = CollapseSource(text);
  if (src.empty()) {
    return loc;
  }
  return absl::StrCat(loc, " ", src);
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
      if (LocInTraceEvent(r->getLocation(), r->getASTContext())) {
        continue;
      }
      TrackedTypeInfo &info = records[RecordKey(r)];
      for (const FieldDecl *f : r->fields()) {
        changed |= PropagateField(r, f, roots, ptr_root_mask, cb_root_mask,
                                  records, info);
      }
    }
  }
}

const Expr *absl_nonnull ExtractMptrSrc(const StmtExpr *absl_nonnull se,
                                        const Expr *absl_nonnull lhs) {
  const Expr *u = lhs->IgnoreParenCasts();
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
      return var->getInit()->IgnoreParenCasts();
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

// One node a matcher excuses from one gate rule. The node and its children
// still meet every other rule.
enum class ExcuseRule {
  kVoidToTracked,
  kOpaqueAddr,
  kOpaqueRaw,
  kMemberAddrCast,
};

struct IdiomExcuse {
  const Stmt *absl_nonnull node;
  ExcuseRule rule;
  std::string_view meaning;
};

bool IsIncrementOrDecrement(const UnaryOperator *absl_nonnull u) {
  return u->isIncrementDecrementOp();
}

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
  QualType bt = base->getType();
  if (bt.isNull() || !bt->isPointerType()) {
    return false;
  }
  return llvm::isa<MemberExpr, DeclRefExpr>(base->IgnoreParenImpCasts()) &&
         IsRecord(bt->getPointeeType(), "list_head");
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
  return vd->hasGlobalStorage() && !types.IsTracked(vd->getType()) &&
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
    return true;
  }
  if (prog.Ours(cf) != nullptr) {
    return false;
  }
  std::string_view n = NameOf(cf);
  return n == "mem_alloc_profiling_enabled" || n == "alloc_tag_save" ||
         n == "alloc_tag_restore" || n == "size_mul" || n == "size_add";
}

bool IsAllocOwnCall(const CallExpr *absl_nonnull call, const FuseProgram &prog,
                    const ASTContext &ctx) {
  if (IsAllocHelperCall(call, prog)) {
    return true;
  }
  const FunctionDecl *cf = call->getDirectCallee();
  return cf != nullptr && AllocCallZeroed(call, cf, prog, ctx).has_value();
}

const CallExpr *absl_nullable ForeignIdiomCall(
    const Stmt *absl_nonnull root, const ASTContext &ctx,
    absl::FunctionRef<bool(const CallExpr *absl_nonnull)> own_call) {
  Statements st;
  st.TraverseStmt(const_cast<Stmt *>(root));
  for (const Stmt *s : st.all) {
    if (const auto *call = llvm::dyn_cast<CallExpr>(s);
        call != nullptr && !own_call(call) && !IsPureBuiltinCall(call) &&
        !IsGuardedCompiletimeAssert(root, call, ctx)) {
      return call;
    }
  }
  return nullptr;
}

// A matcher refuses an assignment, ++/-- or call that is not the idiom's own
// operation: a client takes the idiom for one value and would miss it.
bool IdiomHasForeignEffect(
    const Stmt *absl_nonnull root, const ASTContext &ctx,
    const absl::flat_hash_set<const Stmt *> &own_ops,
    absl::FunctionRef<bool(const CallExpr *absl_nonnull)> own_call) {
  Statements st;
  st.TraverseStmt(const_cast<Stmt *>(root));
  for (const Stmt *s : st.all) {
    if (own_ops.contains(s)) {
      continue;
    }
    if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
        bin != nullptr && bin->isAssignmentOp()) {
      return true;
    }
    if (const auto *u = llvm::dyn_cast<UnaryOperator>(s);
        u != nullptr && IsIncrementOrDecrement(u)) {
      return true;
    }
    if (const auto *call = llvm::dyn_cast<CallExpr>(s);
        call != nullptr && !own_call(call) && !IsPureBuiltinCall(call) &&
        !IsGuardedCompiletimeAssert(root, call, ctx)) {
      return true;
    }
  }
  return false;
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

// Matches direct `*(volatile T *)&x->slot` (or `*(const volatile T *)&x->slot`)
// without skipping arithmetic or type-punning casts.
const MemberExpr *absl_nullable MatchVolatileMemberDeref(
    const Expr *absl_nonnull e, bool require_void_ptr,
    const Expr *absl_nullable &deref_out) {
  const auto *deref = llvm::dyn_cast<UnaryOperator>(StripParenNoOp(e));
  if (deref == nullptr || deref->getOpcode() != clang::UO_Deref) {
    return nullptr;
  }
  const auto *cast = llvm::dyn_cast<CastExpr>(deref->getSubExpr()->IgnoreParens());
  if (cast == nullptr ||
      !cast->getType()->getPointeeType().isVolatileQualified()) {
    return nullptr;
  }
  const auto *addr =
      llvm::dyn_cast<UnaryOperator>(StripParenNoOp(cast->getSubExpr()));
  if (addr == nullptr || addr->getOpcode() != clang::UO_AddrOf) {
    return nullptr;
  }
  const MemberExpr *m = MemberOf(addr->getSubExpr()->IgnoreParens());
  if (m == nullptr) {
    return nullptr;
  }
  QualType pt =
      cast->getType()->getPointeeType().getCanonicalType().getUnqualifiedType();
  QualType mt = m->getType().getCanonicalType().getUnqualifiedType();
  if (pt != mt || (require_void_ptr && !IsVoidPtrType(mt))) {
    return nullptr;
  }
  deref_out = deref;
  return m;
}

const MemberExpr *absl_nullable MatchReadOnceMember(
    const StmtExpr *absl_nonnull se, const ASTContext &ctx,
    bool require_void_ptr,
    const Expr *absl_nullable *absl_nullable deref_out = nullptr) {
  const Expr *last = LastOf(se);
  if (last == nullptr || (require_void_ptr && !IsVoidPtrType(last->getType()))) {
    return nullptr;
  }
  const Expr *deref = nullptr;
  const MemberExpr *m =
      MatchVolatileMemberDeref(last, require_void_ptr, deref);
  if (m == nullptr || deref == nullptr ||
      IdiomHasForeignEffect(se, ctx, {deref}, NoOwnCall)) {
    return nullptr;
  }
  if (deref_out != nullptr) {
    *deref_out = deref;
  }
  return m;
}

bool IsPtrComparisonParent(const Stmt *absl_nonnull p) {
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
  return llvm::isa<clang::IfStmt, clang::WhileStmt, ConditionalOperator>(p);
}

// Matches Linux `RB_CLEAR_NODE(&x->f)` / `RB_EMPTY_NODE(&x->f)`:
// `(&x->f)->__rb_parent_color =/== (unsigned long)(&x->f)`.
bool IsRbNodeSelfOp(const BinaryOperator *absl_nonnull bin,
                    const ASTContext &ctx) {
  if (bin->getOpcode() != clang::BO_Assign &&
      bin->getOpcode() != clang::BO_EQ && bin->getOpcode() != clang::BO_NE) {
    return false;
  }
  const MemberExpr *lhs = MemberOf(bin->getLHS()->IgnoreParenImpCasts());
  if (lhs == nullptr ||
      NameOfField(FieldOf(lhs)) != "rb_node.__rb_parent_color") {
    return false;
  }
  const Expr *lbase = AddressedBy(lhs->getBase()->IgnoreParenImpCasts());
  const Expr *rbase = AddressedBy(bin->getRHS()->IgnoreParenCasts());
  const MemberExpr *lm = lbase == nullptr ? nullptr : MemberOf(lbase);
  const MemberExpr *rm = rbase == nullptr ? nullptr : MemberOf(rbase);
  return lm != nullptr && rm != nullptr && FieldOf(lm) == FieldOf(rm) &&
         !IdiomHasForeignEffect(bin, ctx, {bin}, NoOwnCall);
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

// Matches Linux `WRITE_ONCE(x->slot, val)` DoStmt when `x->slot` is a `void *`
// field; requires `while (0)`, direct `*(volatile T *)&x->slot`, and pure
// surrounding nodes.
const BinaryOperator *absl_nullable MatchWriteOnceVoidField(
    const DoStmt *absl_nonnull ds, const ASTContext &ctx,
    const MemberExpr *absl_nullable &slot_out) {
  if (ConstantOf(ds->getCond(), ctx) != 0) {
    return nullptr;
  }
  Statements st;
  st.TraverseStmt(const_cast<DoStmt *>(ds));
  const BinaryOperator *found = nullptr;
  const Expr *deref = nullptr;
  for (const Stmt *s : st.all) {
    const auto *b = llvm::dyn_cast<BinaryOperator>(s);
    if (b == nullptr || !b->isAssignmentOp()) {
      continue;
    }
    if (found != nullptr || b->getOpcode() != clang::BO_Assign) {
      return nullptr;
    }
    const MemberExpr *m =
        MatchVolatileMemberDeref(b->getLHS(), /*require_void_ptr=*/true, deref);
    if (m == nullptr) {
      return nullptr;
    }
    found = b;
    slot_out = m;
  }
  if (found == nullptr || deref == nullptr) {
    return nullptr;
  }
  return found;
}

bool IsFlOwnerTypedef(QualType t) {
  if (const auto *td = llvm::dyn_cast<clang::TypedefType>(t.getTypePtr())) {
    return std::string_view(td->getDecl()->getName()) == "fl_owner_t";
  }
  return false;
}

using ParentMap = absl::flat_hash_map<const Stmt *, const Stmt *>;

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

struct RawOpaqueRead {
  std::string where;
  const FuseFunction *absl_nonnull fn;
  std::string slot;
  std::string reason;
};

class GateRunner {
 public:
  GateRunner(const FuseProgram &prog, const TrackedTypes &types,
             const SyntaxGateConfig &config)
      : prog_(prog), types_(types), config_(config) {}

  SyntaxGateResult Run() {
    CheckGlobals();
    for (const auto &fp : prog_.functions()) {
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
    if (config_.allowed_external_calls.contains(name) ||
        config_.caller_defs.contains(name)) {
      return true;
    }
    return absl::c_any_of(config_.allowed_external_prefixes,
                          [&](std::string_view p) {
                            return absl::StartsWith(name, p);
                          });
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

  void CheckGlobalInit(const VarDecl *absl_nonnull v, std::string_view where,
                       bool is_cb) {
    if (!v->hasInit()) {
      return;
    }
    bool is_cb_var = config_.cb_table_vars.contains(v->getCanonicalDecl());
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
        const auto *fn = llvm::dyn_cast<FunctionDecl>(ref->getDecl());
        if (fn != nullptr && IsSensitiveFn(fn) && !is_cb_var) {
          Refuse(where, "sensitive function stored in non-cb-table global");
        }
        const auto *rv = llvm::dyn_cast<VarDecl>(ref->getDecl());
        if (rv != nullptr &&
            config_.cb_table_vars.contains(rv->getCanonicalDecl()) &&
            !IsConstTableArrayOf(v, rv)) {
          Refuse(where, "callback table aliased in another global");
        }
      }
      if (StmtTouchesTracked(s) && !CheckTrackedStmt(s, cctx, parents.parent)) {
        return;
      }
    }
  }

  void CheckGlobals() {
    for (const VarDecl *v : prog_.variables()) {
      if (IsDiscardedGlobal(v) ||
          LocInTraceEvent(v->getLocation(), v->getASTContext())) {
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

  // ---- Signatures and tracepoint helpers ----

  bool CheckSignatureOrTrace(const FuseFunction &f) {
    const ASTContext &ctx = f.decl->getASTContext();
    if (LocInTraceEvent(f.decl->getLocation(), ctx)) {
      for (const ParmVarDecl *p : f.decl->parameters()) {
        if (types_.IsNonCbTracked(p->getType()) &&
            !p->getType()->getPointeeType().isConstQualified()) {
          Refuse(f.where, "TRACE_EVENT helper takes non-const tracked param");
        }
      }
      return true;
    }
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
                         const FuseFunction *absl_nonnull fn,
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

  void NoteExcuse(const Stmt *absl_nonnull node, ExcuseRule rule,
                  std::string_view meaning) {
    excuses_[node].push_back({.node = node, .rule = rule, .meaning = meaning});
  }

  bool Excused(const Stmt *absl_nonnull node, ExcuseRule rule) const {
    auto it = excuses_.find(node);
    if (it == excuses_.end()) {
      return false;
    }
    return absl::c_any_of(it->second, [&](const IdiomExcuse &e) {
      return e.rule == rule;
    });
  }

  bool ContainerOfCastFits(const CastExpr *absl_nonnull cast,
                           const ContainerOfInfo &co,
                           const ASTContext &ctx) const {
    if (!IsVoidPtrType(cast->getSubExpr()->IgnoreParenImpCasts()->getType()) &&
        !IsVoidPtrType(cast->getSubExpr()->getType())) {
      return false;
    }
    const RecordDecl *outer =
        cast->getType()->getPointeeType()->getAsRecordDecl();
    if (outer == nullptr || CanonicalRecord(outer) != CanonicalRecord(co.outer)) {
      return false;
    }
    QualType src_t = co.src_ptr->getType().getCanonicalType();
    if (!src_t->isPointerType()) {
      return false;
    }
    (void)ctx;
    return HasFieldAtOffset(co.outer, co.offset, src_t->getPointeeType(), 0);
  }

  void ExcuseContainerOfCasts(const Stmt *absl_nonnull idiom,
                              const ContainerOfInfo &co,
                              const ASTContext &ctx) {
    Statements st;
    st.TraverseStmt(const_cast<Stmt *>(idiom));
    for (const Stmt *s : st.all) {
      const auto *cast = llvm::dyn_cast<CastExpr>(s);
      if (cast == nullptr || !IsVoidPtrType(cast->getSubExpr()->getType()) ||
          !types_.IsNonCbTracked(cast->getType())) {
        continue;
      }
      if (!ContainerOfCastFits(cast, co, ctx)) {
        continue;
      }
      NoteExcuse(cast, ExcuseRule::kVoidToTracked,
                 "container_of outer cast to the tracked object");
    }
  }

  void ExcuseReadOrWriteOnce(const MemberExpr *absl_nonnull slot,
                             const Stmt *absl_nonnull idiom, bool read_once) {
    if (NameOfField(FieldOf(slot)) != kFilePrivateData) {
      return;
    }
    Statements st;
    st.TraverseStmt(const_cast<Stmt *>(idiom));
    for (const Stmt *s : st.all) {
      if (const auto *u = llvm::dyn_cast<UnaryOperator>(s);
          u != nullptr && u->getOpcode() == clang::UO_AddrOf) {
        const MemberExpr *m = MemberOf(u->getSubExpr()->IgnoreParens());
        if (m != nullptr && FieldOf(m) == FieldOf(slot)) {
          // The slot type is verified by the typed READ_ONCE cast recorded in
          // opaque_reads, or by the WRITE_ONCE store checked against those
          // reads.
          NoteExcuse(u, ExcuseRule::kOpaqueAddr,
                     "READ_ONCE/WRITE_ONCE address of file.private_data");
        }
      }
      // Kernel READ_ONCE is
      // `*(const volatile __unqual_scalar_typeof(x) *)&(x)`, and
      // `__unqual_scalar_typeof` is `typeof(_Generic((x), ..., default: (x)))`.
      // Those `(x)` nodes are the READ_ONCE value the gate sees as a raw
      // void * use. The slot type is verified by the typed READ_ONCE cast
      // recorded in opaque_reads.
      if (read_once) {
        if (const auto *m = llvm::dyn_cast<MemberExpr>(s);
            m != nullptr && FieldOf(m) == FieldOf(slot)) {
          NoteExcuse(m, ExcuseRule::kOpaqueRaw,
                     "READ_ONCE value of file.private_data");
        }
      }
    }
  }

  void ExcuseRbNodeAddr(const BinaryOperator *absl_nonnull bin) {
    Statements st;
    st.TraverseStmt(const_cast<BinaryOperator *>(bin));
    for (const Stmt *s : st.all) {
      const auto *u = llvm::dyn_cast<UnaryOperator>(s);
      if (u == nullptr || u->getOpcode() != clang::UO_AddrOf) {
        continue;
      }
      const MemberExpr *m = MemberOf(u->getSubExpr()->IgnoreParens());
      if (m == nullptr) {
        continue;
      }
      // Unit tests use target.rb; the kernels use fuse_file.polled_node. The
      // matcher has already required both sides to name this same member.
      NoteExcuse(u, ExcuseRule::kMemberAddrCast,
                 "RB_CLEAR_NODE/RB_EMPTY_NODE address of the rb_node member");
    }
  }

  void MarkDomainSubtree(const Stmt *absl_nonnull root) {
    Statements st;
    st.TraverseStmt(const_cast<Stmt *>(root));
    for (const Stmt *s : st.all) {
      domain_skipped_.insert(s);
    }
  }

  void CollectStmtExprIdiom(const StmtExpr *absl_nonnull se,
                            const FuseFunction &f, const ParentMap &parent) {
    const ASTContext &ctx = f.decl->getASTContext();
    auto note_se = [&](const StmtExpr *absl_nonnull root) {
      Statements st;
      st.TraverseStmt(const_cast<StmtExpr *>(root));
      for (const Stmt *s : st.all) {
        if (const auto *inner = llvm::dyn_cast<StmtExpr>(s)) {
          checked_idiom_se_.insert(inner);
        }
      }
    };
    if (std::optional<ContainerOfInfo> co = CanonicalContainerOf(se, ctx);
        co.has_value()) {
      note_se(se);
      ExcuseContainerOfCasts(se, *co, ctx);
      return;
    }
    if (std::optional<ContainerOfInfo> co = IsListFirstEntryOrNull(se, ctx);
        co.has_value()) {
      note_se(se);
      const Expr *last = LastOf(se);
      const auto *cond =
          last == nullptr
              ? nullptr
              : llvm::dyn_cast<clang::ConditionalOperator>(
                    last->IgnoreParenCasts());
      const auto *inner =
          cond == nullptr ? nullptr
                          : llvm::dyn_cast<StmtExpr>(
                                cond->getTrueExpr()->IgnoreParenCasts());
      if (inner != nullptr) {
        checked_idiom_se_.insert(inner);
        ExcuseContainerOfCasts(inner, *co, ctx);
      }
      return;
    }
    if (AllocStmtExprZeroed(se, prog_, types_, ctx).has_value()) {
      Statements st;
      st.TraverseStmt(const_cast<StmtExpr *>(se));
      for (const Stmt *s : st.all) {
        if (const auto *inner = llvm::dyn_cast<StmtExpr>(s)) {
          checked_idiom_se_.insert(inner);
        }
      }
      return;
    }
    if (const MemberExpr *rm =
            MatchReadOnceMember(se, ctx, /*require_void_ptr=*/true)) {
      note_se(se);
      ExcuseReadOrWriteOnce(rm, se, /*read_once=*/true);
      CheckOpaqueReadUse(se, NameOfField(FieldOf(rm)), f, parent,
                         types_.IsTracked(rm->getBase()->getType()));
    }
  }

  void CollectDoStmtIdiom(const DoStmt *absl_nonnull ds, const FuseFunction &f) {
    const ASTContext &ctx = f.decl->getASTContext();
    if (IsWriteOnceConstCbTable(ds, types_, ctx)) {
      return;
    }
    const MemberExpr *slot_m = nullptr;
    if (const BinaryOperator *assign = MatchWriteOnceVoidField(ds, ctx, slot_m);
        assign != nullptr) {
      std::string slot = NameOfField(FieldOf(slot_m));
      QualType rhs_type = assign->getRHS()->IgnoreParenCasts()->getType();
      bool is_null = IsNullExpr(assign->getRHS(), ctx);
      if (!is_null && types_.IsTracked(rhs_type) &&
          !config_.opaque_slots.contains(slot)) {
        return;
      }
      if (const CallExpr *foreign =
              ForeignIdiomCall(ds, ctx, NoOwnCall);
          foreign != nullptr) {
        const FunctionDecl *cf = foreign->getDirectCallee();
        Refuse(f.where,
               absl::StrCat("call ",
                            cf == nullptr ? "indirect" : NameOf(cf),
                            " inside WRITE_ONCE",
                            LocationText(foreign, ctx)));
      }
      Statements wo;
      wo.TraverseStmt(const_cast<DoStmt *>(ds));
      for (const Stmt *s : wo.all) {
        if (const auto *u = llvm::dyn_cast<UnaryOperator>(s);
            u != nullptr && IsIncrementOrDecrement(u)) {
          Refuse(f.where, absl::StrCat("increment inside WRITE_ONCE",
                                       LocationText(u, ctx)));
        }
      }
      ExcuseReadOrWriteOnce(slot_m, ds, /*read_once=*/false);
      RecordOpaqueStore(f.where, &f, std::move(slot), rhs_type, is_null);
    }
  }

  void CollectIdioms(const FuseFunction &f, const ParentMap &parent) {
    const ASTContext &ctx = f.decl->getASTContext();
    for (const Stmt *s : f.stmts) {
      if (config_.is_domain_idiom.has_value() &&
          (*config_.is_domain_idiom)(s, ctx) &&
          !IdiomHasForeignEffect(s, ctx, {s}, NoOwnCall)) {
        // PR 201's end_once sets is_domain_idiom; keep its skip.
        MarkDomainSubtree(s);
      } else if (const auto *se = llvm::dyn_cast<StmtExpr>(s)) {
        CollectStmtExprIdiom(se, f, parent);
      } else if (const auto *cast = llvm::dyn_cast<CastExpr>(s);
                 cast != nullptr &&
                 CanonicalDirectContainerOf(cast, ctx).has_value()) {
        ExcuseContainerOfCasts(cast, *CanonicalDirectContainerOf(cast, ctx),
                               ctx);
      } else if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
                 bin != nullptr && IsRbNodeSelfOp(bin, ctx)) {
        ExcuseRbNodeAddr(bin);
      } else if (const auto *ds = llvm::dyn_cast<DoStmt>(s)) {
        CollectDoStmtIdiom(ds, f);
      }
    }
  }

  // ---- Opaque slot recording & read-use checking ----

  void RecordOpaqueStoreStmt(const Stmt *absl_nonnull s,
                             const FuseFunction &f) {
    const ASTContext &ctx = f.decl->getASTContext();
    if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
        bin != nullptr && bin->getOpcode() == clang::BO_Assign) {
      const MemberExpr *lm = MemberOf(bin->getLHS()->IgnoreParenCasts());
      if (lm != nullptr) {
        std::string slot = NameOfField(FieldOf(lm));
        if (IsOpaqueSlotField(slot, FieldOf(lm)->getType())) {
          RecordOpaqueStore(f.where, &f, std::move(slot),
                            bin->getRHS()->IgnoreParenCasts()->getType(),
                            IsNullExpr(bin->getRHS(), ctx));
        }
      }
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
        RecordOpaqueStore(f.where, &f, std::move(full),
                          fexpr->IgnoreParenCasts()->getType(),
                          IsNullExpr(fexpr, ctx));
      }
    }
  }

  void CheckOpaqueReadUse(const Expr *absl_nonnull expr,
                          const std::string &slot, const FuseFunction &f,
                          const ParentMap &parent, bool base_tracked) {
    const ASTContext &ctx = f.decl->getASTContext();
    const Stmt *p = ParentPastL2R(expr, parent);
    if (IsPtrComparisonParent(p)) {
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
        c != nullptr && c->getCastKind() == clang::CK_BitCast) {
      if (const RecordDecl *r = RecordOf(c->getType()); r != nullptr) {
        if (types_.IsTracked(c->getType())) {
          res_.opaque_reads[slot].insert(RecordKey(r));
          opaque_readers_[slot].insert(&f);
        }
        return;
      }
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

  // ---- Tracked-touch predicates ----

  bool ArgTouchesTracked(const Expr *absl_nonnull a) const {
    if (types_.IsTracked(a->getType()) ||
        types_.IsTracked(a->IgnoreParenCasts()->getType())) {
      return true;
    }
    const Expr *ad = AddressedBy(a->IgnoreParenCasts());
    const MemberExpr *m = ad == nullptr ? nullptr : MemberOf(ad);
    return m != nullptr && types_.IsTracked(m->getBase()->getType());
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
                              return ArgTouchesTracked(a);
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
    const FieldDecl *fd = FieldOf(m);
    const RecordDecl *rec = fd->getParent();
    bool union_tracked =
        m->getType()->isRecordType()
            ? types_.IsNonCbTracked(m->getType())
            : (types_.InfoOfType(m->getType()).mask() &
               types_.ptr_root_mask()) != 0;
    if (rec->isUnion() && union_tracked) {
      bool any_other_non_tracked =
          absl::c_any_of(rec->fields(), [&](const FieldDecl *absl_nonnull o) {
            return o != fd && !types_.IsNonCbTracked(o->getType());
          });
      bool val_union_ok =
          (rec->getIdentifier() == nullptr ||
           config_.allow_verified_val_unions) &&
          types_.InfoOfRecord(rec).val_mask != 0;
      if (any_other_non_tracked && !val_union_ok) {
        Refuse(cctx.where, absl::StrCat("union member access on tracked type",
                                        LocationText(m, cctx.ctx)));
        return false;
      }
    }
    return true;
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
    const MemberExpr *rm =
        MatchReadOnceMember(se, ctx, /*require_void_ptr=*/true);
    const RecordDecl *r =
        cast->getType()->getPointeeType()->getAsRecordDecl();
    if (rm == nullptr || r == nullptr) {
      return false;
    }
    std::string slot = NameOfField(FieldOf(rm));
    res_.opaque_reads[slot].insert(RecordKey(r));
    opaque_readers_[slot].insert(&f);
    return true;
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
      if (cf != nullptr &&
          (AllocCallZeroed(call, cf, prog_, cctx.ctx).has_value() ||
           IsErrPtrHelper(NameOf(cf)))) {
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
                                    LocationText(cast, cctx.ctx)));
    return false;
  }

  bool IsAllowedVoidCallTarget(const CallExpr *absl_nonnull call,
                               const CastExpr *absl_nonnull cast) {
    const FunctionDecl *cf = call->getDirectCallee();
    if (cf == nullptr) {
      return false;
    }
    std::string_view n = NameOf(cf);
    if (IsFreeHelper(n) || IsErrPtrHelper(n) || IsMemsetName(n) ||
        config_.caller_defs.contains(n) || IsAllowedExternalCall(n)) {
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
      const Expr *deref = nullptr;
      const MemberExpr *wm =
          MatchVolatileMemberDeref(bin->getLHS(), /*require_void_ptr=*/true,
                                   deref);
      return wm != nullptr &&
             config_.opaque_slots.contains(NameOfField(FieldOf(wm)));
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
      if (IsAllowedVoidTarget(cast, parent)) {
        return true;
      }
      Refuse(cctx.where, absl::StrCat("disallowed cast of tracked type to void *",
                                      LocationText(cast, cctx.ctx)));
      return false;
    }
    Refuse(cctx.where, absl::StrCat("disallowed pointer cast on tracked type",
                                    LocationText(cast, cctx.ctx)));
    return false;
  }

  bool CheckCastStmt(const CastExpr *absl_nonnull cast,
                     const CheckContext &cctx, const ParentMap &parent) {
    QualType dst = cast->getType();
    if (dst->isPointerType() && dst->getPointeeType().isVolatileQualified() &&
        types_.IsTracked(dst)) {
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

  bool CheckAddrOfMemberCast(const CastExpr *absl_nonnull c,
                             const UnaryOperator *absl_nonnull u,
                             std::string_view fn, const CheckContext &cctx,
                             const ParentMap &parent) {
    if (c->getCastKind() == clang::CK_PointerToIntegral ||
        (c->getCastKind() == clang::CK_BitCast &&
         !IsVoidPtrType(c->getType()))) {
      if (Excused(u, ExcuseRule::kMemberAddrCast)) {
        return true;
      }
      Refuse(cctx.where, absl::StrCat("casts address of member ", fn,
                                      LocationText(u, cctx.ctx)));
      return false;
    }
    if (c->getCastKind() != clang::CK_BitCast) {
      return true;
    }
    const Stmt *cp = ParentPast(c, parent);
    if (llvm::isa<DeclStmt>(cp)) {
      Refuse(cctx.where, absl::StrCat("stores address of member ", fn,
                                      " in void *", LocationText(u, cctx.ctx)));
      return false;
    }
    return true;
  }

  bool CheckAddrOfMember(const UnaryOperator *absl_nonnull u,
                         const MemberExpr *absl_nonnull m,
                         const CheckContext &cctx, const ParentMap &parent) {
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
    if (types_.IsTracked(m->getType())) {
      return true;
    }
    if (!config_.allow_unconverted_field_addr) {
      Refuse(cctx.where, absl::StrCat("takes address of member ", fn,
                                      LocationText(u, cctx.ctx)));
      return false;
    }
    const Stmt *p = ParentPastL2R(u, parent);
    if (const auto *c = llvm::dyn_cast<CastExpr>(p)) {
      return CheckAddrOfMemberCast(c, u, fn, cctx, parent);
    }
    if (const auto *b = llvm::dyn_cast<BinaryOperator>(p);
        b != nullptr && b->isAdditiveOp()) {
      Refuse(cctx.where, absl::StrCat("pointer arithmetic on member ", fn,
                                      LocationText(u, cctx.ctx)));
      return false;
    }
    if (llvm::isa<clang::ArraySubscriptExpr>(p)) {
      Refuse(cctx.where, absl::StrCat("subscript on member ", fn,
                                      LocationText(u, cctx.ctx)));
      return false;
    }
    return true;
  }

  bool CheckUnaryStmt(const UnaryOperator *absl_nonnull u,
                      const CheckContext &cctx, const ParentMap &parent) {
    switch (u->getOpcode()) {
      case clang::UO_LNot:
      case clang::UO_Deref:
        return true;
      case clang::UO_AddrOf: {
        const Expr *sub = u->getSubExpr()->IgnoreParens();
        if (const MemberExpr *m = MemberOf(sub)) {
          return CheckAddrOfMember(u, m, cctx, parent);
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
        bin->getOpcode() == clang::BO_LOr) {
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
      if (m == nullptr) {
        return false;
      }
      return config_.allow_typed_field_addr_ext_calls ||
             (types_.InfoOfType(m->getBase()->getType()).val_mask &
              config_.allow_typed_external_roots) != 0;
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
                (types_.InfoOfType(call->getArg(0)->IgnoreParenCasts()->getType())
                     .val_mask &
                 config_.allow_zero_memset_roots) != 0;
      if (!ok) {
        Refuse(cctx.where, absl::StrCat("disallowed memset on tracked object",
                                        LocationText(call, cctx.ctx)));
      }
      return ok;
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

  bool CheckCallStmt(const CallExpr *absl_nonnull call,
                     const CheckContext &cctx) {
    const FunctionDecl *callee = call->getDirectCallee();
    if (callee == nullptr) {
      const MemberExpr *m = MemberOf(call->getCallee()->IgnoreParenImpCasts());
      if (m != nullptr &&
          types_.InfoOfType(m->getBase()->getType()).has_cb_table &&
          (!m->getBase()->getType()->isPointerType() ||
           m->getBase()->getType()->getPointeeType().isConstQualified())) {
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
        return CheckUnaryStmt(llvm::cast<UnaryOperator>(s), cctx, parent);
      case Stmt::BinaryOperatorClass:
        return CheckBinaryStmt(llvm::cast<BinaryOperator>(s), cctx);
      case Stmt::ConditionalOperatorClass:
        return CheckConditionalStmt(llvm::cast<ConditionalOperator>(s), cctx);
      case Stmt::StmtExprClass:
        if (config_.allow_checked_stmt_expr ||
            checked_idiom_se_.contains(llvm::cast<StmtExpr>(s))) {
          return true;
        }
        Refuse(cctx.where,
               absl::StrCat("disallowed statement expression on tracked type",
                            LocationText(s, cctx.ctx)));
        return false;
      case Stmt::CallExprClass:
        return CheckCallStmt(llvm::cast<CallExpr>(s), cctx);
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
    if (cf == nullptr || !config_.caller_defs.contains(NameOf(cf))) {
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

  bool CheckStmtInFunction(const Stmt *absl_nonnull s, const FuseFunction &f,
                           const ParentMap &parent) {
    if (const auto *asm_stmt = llvm::dyn_cast<GCCAsmStmt>(s)) {
      return CheckAsmStmt(asm_stmt, f);
    }
    if (domain_skipped_.contains(s)) {
      return true;
    }
    RecordOpaqueStoreStmt(s, f);
    if (const auto *m = llvm::dyn_cast<MemberExpr>(s)) {
      const FieldDecl *fd = FieldOf(m);
      std::string slot = NameOfField(fd);
      if (IsOpaqueSlotField(slot, fd->getType())) {
        CheckOpaqueReadUse(m, slot, f, parent,
                           types_.IsTracked(m->getBase()->getType()));
      }
    }
    if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
      RecordCallerCbParams(call, f);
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
    return !StmtTouchesTracked(s) || CheckTrackedStmt(s, cctx, parent);
  }

  void CheckFunction(const FuseFunction &f) {
    if (CheckSignatureOrTrace(f)) {
      return;
    }
    ParentCollector parents;
    parents.TraverseStmt(const_cast<Stmt *>(f.decl->getBody()));
    excuses_.clear();
    checked_idiom_se_.clear();
    domain_skipped_.clear();
    CollectIdioms(f, parents.parent);
    for (const Stmt *s : f.stmts) {
      if (!CheckStmtInFunction(s, f, parents.parent)) {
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
      if (!slot.starts_with(kCbParamPrefix)) {
        continue;
      }
      bool has_store = absl::c_any_of(
          res_.opaque_stores,
          [&](const OpaqueStoreRecord &st) { return st.slot == slot; });
      if (!has_store) {
        Refuse(slot.substr(kCbParamPrefix.size()),
               "unverified void * parameter cast to tracked type");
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
          !config_.opaque_slots.contains(r.slot) &&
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

  void CheckOpaqueSlots() {
    absl::flat_hash_set<const FuseFunction *> disjoint_fop_only;
    absl::flat_hash_set<const FuseFunction *> shared_or_called;
    ComputeDisjointFop(disjoint_fop_only, shared_or_called);
    CheckOpaqueReads();
    CheckOpaqueStores(disjoint_fop_only, shared_or_called);
    CheckRawOpaqueReads(disjoint_fop_only, shared_or_called);
  }

  void CheckVoidPtrPtrDeref(const UnaryOperator *absl_nonnull u,
                            const FuseFunction &f, const ParentMap &parent) {
    const MemberExpr *m = MemberOf(u->getSubExpr()->IgnoreParenImpCasts());
    if (m == nullptr ||
        !void_ptr_ptr_fields_.contains(NameOfField(FieldOf(m)))) {
      return;
    }
    const ASTContext &ctx = f.decl->getASTContext();
    const Stmt *p = ParentPastL2R(u, parent);
    if (IsPtrComparisonParent(p)) {
      return;
    }
    if (const auto *b = llvm::dyn_cast<BinaryOperator>(p);
        b != nullptr && b->getOpcode() == clang::BO_Assign &&
        b->getLHS()->IgnoreParenImpCasts() == u) {
      QualType rt = b->getRHS()->IgnoreParenCasts()->getType();
      if (!types_.IsTracked(rt) && !IsVoidPtrType(rt)) {
        return;
      }
    }
    Refuse(f.where, absl::StrCat("unsafe dereference of opaque slot pointer ",
                                 NameOfField(FieldOf(m)),
                                 LocationText(u, ctx)));
  }

  void CheckVoidPtrPtrTargets() {
    if (void_ptr_ptr_fields_.empty()) {
      return;
    }
    for (const auto &fp : prog_.functions()) {
      ParentCollector parents;
      parents.TraverseStmt(const_cast<Stmt *>(fp->decl->getBody()));
      for (const Stmt *s : fp->stmts) {
        if (const auto *u = llvm::dyn_cast<UnaryOperator>(s);
            u != nullptr && u->getOpcode() == clang::UO_Deref) {
          CheckVoidPtrPtrDeref(u, *fp, parents.parent);
        }
      }
    }
  }

  // Verifies that when a typed-external root (e.g. `struct file *`) is cast to
  // `fl_owner_t` (an opaque lock-owner identity token), no `fl_owner_t` value
  // in fs/fuse is ever cast to a pointer, dereferenced, or passed to a byte
  // copy.
  void CheckFlOwnerStmt(const Stmt *absl_nonnull s, const FuseFunction &f) {
    const ASTContext &ctx = f.decl->getASTContext();
    if (const auto *c = llvm::dyn_cast<CastExpr>(s);
        c != nullptr && IsFlOwnerTypedef(c->getSubExpr()->getType()) &&
        c->getCastKind() == clang::CK_BitCast) {
      Refuse(f.where,
             absl::StrCat("fl_owner_t cast to pointer", LocationText(c, ctx)));
    }
    if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
      const FunctionDecl *cf = call->getDirectCallee();
      if (cf != nullptr &&
          (IsByteCopyName(NameOf(cf)) || IsMemsetName(NameOf(cf))) &&
          absl::c_any_of(call->arguments(), [](const Expr *absl_nonnull a) {
            return IsFlOwnerTypedef(a->IgnoreParenImpCasts()->getType());
          })) {
        Refuse(f.where, absl::StrCat("fl_owner_t passed to ", NameOf(cf),
                                     LocationText(call, ctx)));
      }
    }
  }

  void CheckFlOwnerOpaqueUse() {
    if (!used_fl_owner_cast_) {
      return;
    }
    for (const auto &fp : prog_.functions()) {
      for (const Stmt *s : fp->stmts) {
        CheckFlOwnerStmt(s, *fp);
      }
    }
  }

  const FuseProgram &prog_;
  const TrackedTypes &types_;
  const SyntaxGateConfig &config_;
  SyntaxGateResult res_;
  absl::flat_hash_map<std::string, absl::flat_hash_set<const FuseFunction *>>
      opaque_readers_;
  absl::flat_hash_set<std::string> tracked_stored_slots_;
  std::vector<RawOpaqueRead> raw_opaque_reads_;
  absl::flat_hash_set<std::string> void_ptr_ptr_fields_;
  bool used_fl_owner_cast_ = false;
  absl::flat_hash_map<const Stmt *, std::vector<IdiomExcuse>> excuses_;
  absl::flat_hash_set<const StmtExpr *> checked_idiom_se_;
  absl::flat_hash_set<const Stmt *> domain_skipped_;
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

bool LocInTraceEvent(clang::SourceLocation loc, const ASTContext &ctx) {
  const clang::SourceManager &sm = ctx.getSourceManager();
  while (loc.isMacroID()) {
    std::string m =
        clang::Lexer::getImmediateMacroName(loc, sm, ctx.getLangOpts()).str();
    if (IsTraceEventMacroName(m)) {
      return true;
    }
    loc = sm.getImmediateMacroCallerLoc(loc);
  }
  return false;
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
  out.ptr_root_mask_ = ptr_root_mask;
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
    const Expr *absl_nonnull init, const ASTContext &ctx,
    const Expr *absl_nullable &deref_out) {
  const Expr *u = init->IgnoreParenImpCasts();
  if (const auto *m = MemberOf(u);
      m != nullptr && NameOfField(FieldOf(m)) == "list_head.next") {
    return m;
  }
  const auto *se = llvm::dyn_cast<StmtExpr>(u);
  if (se == nullptr) {
    return nullptr;
  }
  const MemberExpr *m =
      MatchReadOnceMember(se, ctx, /*require_void_ptr=*/false, &deref_out);
  return (m != nullptr && NameOfField(FieldOf(m)) == "list_head.next")
             ? m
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
          IdiomHasForeignEffect(a, ctx, {}, [&](const CallExpr *c) {
            return IsAllocOwnCall(c, prog, ctx);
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
                                [&](const CallExpr *c) {
                                  return IsAllocOwnCall(c, prog, ctx);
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
  return !IdiomHasForeignEffect(st, ctx, {}, [&](const CallExpr *c) {
    return IsAllocOwnCall(c, prog, ctx);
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
               !IdiomHasForeignEffect(st, ctx, {}, [&](const CallExpr *c) {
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
    if (IdiomHasForeignEffect(st, ctx, {}, [&](const CallExpr *c) {
          return IsAllocOwnCall(c, prog, ctx);
        })) {
      return false;
    }
  }
  if (ifs == nullptr || ifs->getElse() == nullptr ||
      IdiomHasForeignEffect(ifs->getCond(), ctx, {}, [&](const CallExpr *c) {
        return IsAllocOwnCall(c, prog, ctx);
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

bool ParseContainerSub(const Expr *absl_nonnull inner_expr,
                       const ASTContext &ctx,
                       const Expr *absl_nonnull &lhs_out, int64_t &off_out) {
  const auto *sub = llvm::dyn_cast<BinaryOperator>(inner_expr);
  if (sub == nullptr || sub->getOpcode() != clang::BO_Sub) {
    lhs_out = inner_expr;
    off_out = 0;
    return true;
  }
  if (!IsByteScalePtr(sub->getLHS()->getType())) {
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
               !IdiomHasForeignEffect(a, ctx, {}, [&](const CallExpr *c) {
                 return IsAllocOwnCall(c, prog, ctx);
               });
      });
  return args_ok ? z : std::nullopt;
}

const Expr *absl_nullable MatchVolatileCbTableLhs(const Expr *absl_nonnull lhs) {
  const auto *deref = llvm::dyn_cast<UnaryOperator>(StripParenNoOp(lhs));
  if (deref == nullptr || deref->getOpcode() != clang::UO_Deref) {
    return nullptr;
  }
  const auto *cast =
      llvm::dyn_cast<CastExpr>(deref->getSubExpr()->IgnoreParens());
  if (cast == nullptr ||
      !cast->getType()->getPointeeType().isVolatileQualified()) {
    return nullptr;
  }
  const Expr *inner = StripParenNoOp(cast->getSubExpr());
  if (const auto *addr = llvm::dyn_cast<UnaryOperator>(inner);
      addr != nullptr && addr->getOpcode() == clang::UO_AddrOf) {
    const Expr *obj = addr->getSubExpr()->IgnoreParens();
    return (MemberOf(obj) != nullptr || NamedVariable(obj) != nullptr)
               ? deref
               : nullptr;
  }
  return NamedVariable(inner) != nullptr ? deref : nullptr;
}

}  // namespace

std::optional<ContainerOfInfo> CanonicalContainerOf(const StmtExpr *absl_nonnull se,
                                                    const ASTContext &ctx) {
  const Expr *last = LastOf(se);
  if (last == nullptr) {
    return std::nullopt;
  }
  QualType lt = last->getType().getCanonicalType();
  const RecordDecl *outer =
      lt->isPointerType() ? lt->getPointeeType()->getAsRecordDecl() : nullptr;
  if (outer == nullptr || outer->getDefinition() == nullptr) {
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
  if (!ParseContainerSub(last->IgnoreParenCasts(), ctx, lhs, off)) {
    return std::nullopt;
  }
  const Expr *src = ExtractMptrSrc(se, lhs);
  QualType src_t = src->getType().getCanonicalType();
  if (!src_t->isPointerType() || IsByteScalePtr(src_t) ||
      !HasFieldAtOffset(outer, off, src_t->getPointeeType(), 0)) {
    return std::nullopt;
  }
  return ContainerOfInfo{.src_ptr = src, .outer = outer, .offset = off};
}

std::optional<ContainerOfInfo> CanonicalDirectContainerOf(
    const CastExpr *absl_nonnull cast, const ASTContext &ctx) {
  QualType lt = cast->getType().getCanonicalType();
  const RecordDecl *outer =
      lt->isPointerType() ? lt->getPointeeType()->getAsRecordDecl() : nullptr;
  if (outer == nullptr || outer->getDefinition() == nullptr ||
      IdiomHasForeignEffect(cast, ctx, {}, NoOwnCall)) {
    return std::nullopt;
  }
  const Expr *inner = cast->getSubExpr()->IgnoreParenCasts();
  const auto *sub = llvm::dyn_cast<BinaryOperator>(inner);
  if (sub == nullptr || sub->getOpcode() != clang::BO_Sub ||
      !IsByteScalePtr(sub->getLHS()->getType())) {
    return std::nullopt;
  }
  std::optional<int64_t> c = ConstantOf(sub->getRHS(), ctx);
  if (!c.has_value() || *c < 0) {
    return std::nullopt;
  }
  const Expr *src = sub->getLHS()->IgnoreParenCasts();
  QualType src_t = src->getType().getCanonicalType();
  if (!src_t->isPointerType() || IsByteScalePtr(src_t) ||
      !HasFieldAtOffset(outer, *c, src_t->getPointeeType(), 0)) {
    return std::nullopt;
  }
  return ContainerOfInfo{.src_ptr = src, .outer = outer, .offset = *c};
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
  const Expr *ro_deref = nullptr;
  const MemberExpr *next_m =
      MatchListNextExpr(pos_var->getInit(), ctx, ro_deref);
  const VarDecl *head_var =
      next_m == nullptr ? nullptr : NamedVariable(next_m->getBase());
  if (head_var == nullptr || (decls.size() == 2 && head_var != decls[0]) ||
      !MatchesListEntryCond(cond, pos_var, head_var) ||
      NamedVariable(co->src_ptr) != pos_var) {
    return std::nullopt;
  }
  absl::flat_hash_set<const Stmt *> own;
  if (ro_deref != nullptr) {
    own.insert(ro_deref);
  }
  return IdiomHasForeignEffect(se, ctx, own, NoOwnCall) ? std::nullopt : co;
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
  if (prog.Ours(callee) != nullptr ||
      !IsVoidPtrType(callee->getReturnType()) ||
      call->getNumArgs() < kAllocMinArgs) {
    return std::nullopt;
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

bool IsWriteOnceConstCbTable(const Stmt *absl_nonnull root,
                             const TrackedTypes &types,
                             const ASTContext &ctx) {
  const auto *ds = llvm::dyn_cast<DoStmt>(root);
  if (ds == nullptr || ConstantOf(ds->getCond(), ctx) != 0) {
    return false;
  }
  Statements st;
  st.TraverseStmt(const_cast<DoStmt *>(ds));
  const BinaryOperator *found = nullptr;
  const Expr *deref = nullptr;
  for (const Stmt *s : st.all) {
    const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
    if (assign == nullptr || !assign->isAssignmentOp()) {
      continue;
    }
    if (found != nullptr || assign->getOpcode() != clang::BO_Assign ||
        !types.InfoOfType(assign->getLHS()->getType()).has_cb_table ||
        !IsConstCbTableAssign(assign)) {
      return false;
    }
    deref = MatchVolatileCbTableLhs(assign->getLHS());
    if (deref == nullptr) {
      return false;
    }
    found = assign;
  }
  return found != nullptr && deref != nullptr &&
         !IdiomHasForeignEffect(ds, ctx, {found, deref}, NoOwnCall);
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

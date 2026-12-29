// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Refuse-by-default extraction of the `end` callback rows (end_once.md):
//   Layer 0: shared RunSyntaxGate (syntax_gate.h) plus end-specific rules.
//   Layer 1: end-caller CFG dominator & 3-bit lattice (FR_FINISHED).
//   Layer 2: send-funnel CFG analysis & request-allocation/publish summaries.
//   Layer 3: inter-procedural summaries, owner invariants & external callers.
#include "kernel/extract/end_once.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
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
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/bit_ops.h"
#include "kernel/extract/cfg_worklist.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::BinaryOperator;
using clang::CallExpr;
using clang::CastExpr;
using clang::CFGBlock;
using clang::ConditionalOperator;
using clang::Decl;
using clang::DeclRefExpr;
using clang::DeclStmt;
using clang::Expr;
using clang::FieldDecl;
using clang::FunctionDecl;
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

constexpr std::string_view kFuseArgs = "fuse_args";
constexpr std::string_view kArgsEnd = "fuse_args.end";
constexpr std::string_view kReqArgs = "fuse_req.args";
constexpr std::string_view kFlags = "fuse_req.flags";
constexpr std::string_view kFinished = "FR_FINISHED";
constexpr unsigned kArgsBit = 0;
constexpr unsigned kReqBit = 1;
constexpr unsigned kMemsetMinArgs = 3;  // memset(dst, byte, len)

using ParentMap = absl::flat_hash_map<const Stmt *, const Stmt *>;

// ---- Domain type & AST predicates ----

bool IsEndSourceFile(std::string_view where) {
  return where.substr(0, where.find(':')).ends_with(".c");
}

std::string_view RecordOfField(std::string_view field) {
  return field.substr(0, field.find('.'));
}

std::string FieldAt(const Expr *absl_nonnull e) {
  const Expr *u = e->IgnoreParenCasts();
  if (const Expr *ad = AddressedBy(u)) {
    u = ad;
  }
  const MemberExpr *m = MemberOf(u);
  return m == nullptr ? "" : NameOfField(FieldOf(m));
}

bool IsFuseArgsPtr(QualType t) {
  return t->isPointerType() && IsRecord(t->getPointeeType(), kFuseArgs);
}

bool IsFuseReqPtr(QualType t) {
  return t->isPointerType() && IsRecord(t->getPointeeType(), "fuse_req");
}

bool IsEndCall(const CallExpr *absl_nonnull call) {
  const MemberExpr *m = MemberOf(call->getCallee()->IgnoreParenImpCasts());
  return m != nullptr && NameOfField(FieldOf(m)) == kArgsEnd;
}

bool IsIomapCtxRecord(std::string_view name) {
  constexpr std::array<std::string_view, 2> kNames = {"iomap_read_folio_ctx",
                                                      "iomap_writepage_ctx"};
  return absl::c_linear_search(kNames, name);
}

bool IsIomapCtxSlot(std::string_view slot) {
  constexpr std::array<std::string_view, 2> kSlots = {
      "iomap_read_folio_ctx.read_ctx", "iomap_writepage_ctx.wb_ctx"};
  return absl::c_linear_search(kSlots, slot);
}

bool IsOpaqueSlotName(std::string_view field) {
  constexpr std::array<std::string_view, 4> kSlots = {
      "file.private_data", "fuse_req.ring_entry",
      "iomap_read_folio_ctx.read_ctx", "iomap_writepage_ctx.wb_ctx"};
  return absl::c_linear_search(kSlots, field);
}

bool IsArgsOrHolderVal(const TrackedTypes &types, QualType t) {
  return !t->isPointerType() && types.HasValBit(t, kArgsBit);
}

bool IsArgsOrHolderPtr(const TrackedTypes &types, QualType t) {
  return t->isPointerType() && types.HasValBit(t, kArgsBit);
}

bool IsArgsOwnerVal(const TrackedTypes &types, QualType t) {
  return !t->isPointerType() && !types.HasValBit(t, kArgsBit) &&
         types.HasAnyBit(t, kArgsBit);
}

bool IsReqOwnerType(const TrackedTypes &types, QualType t) {
  return !types.HasValBit(t, kReqBit) && types.HasAnyBit(t, kReqBit);
}

enum class Bucket { kArgsVal, kReqVal, kOwner };

Bucket TrackedBucket(const TrackedTypes &types, QualType t) {
  if (types.HasValBit(t, kArgsBit)) {
    return Bucket::kArgsVal;
  }
  return types.HasValBit(t, kReqBit) ? Bucket::kReqVal : Bucket::kOwner;
}

bool IsListOrRbNodePtr(QualType t) {
  constexpr std::array<std::string_view, 2> kNodeTypes = {"list_head",
                                                          "rb_node"};
  QualType pt = t->getPointeeType();
  return absl::c_any_of(
      kNodeTypes, [&](std::string_view tn) { return IsRecord(pt, tn); });
}

bool IsPlainLvalueChain(const Expr *absl_nonnull e) {
  for (;;) {
    e = e->IgnoreParenImpCasts();
    if (e->getType().isVolatileQualified()) {
      return false;
    }
    if (const auto *m = llvm::dyn_cast<MemberExpr>(e)) {
      e = m->getBase();
      continue;
    }
    return llvm::isa<DeclRefExpr>(e);
  }
}

absl::btree_set<std::string> CountedFieldsFrom(
    std::span<const std::string> rows) {
  absl::btree_set<std::string> fields;
  constexpr std::string_view kCount = " | count=";
  for (std::string_view row : rows) {
    size_t pos = row.find(kCount);
    if (pos == std::string_view::npos || !absl::StrContains(row, " counted ")) {
      continue;
    }
    std::string_view rest = row.substr(pos + kCount.size());
    fields.emplace(rest.substr(0, rest.find(' ')));
  }
  return fields;
}

template <typename K, typename V>
absl::flat_hash_map<K, V> IntersectCopy(
    const absl::flat_hash_map<K, V> &a, const absl::flat_hash_map<K, V> &b) {
  absl::flat_hash_map<K, V> out = a;
  IntersectEqualMap(out, b);
  return out;
}

std::optional<BitOp> FlagOp(const CallExpr *absl_nonnull call,
                            const ASTContext &ctx) {
  const FunctionDecl *callee = call->getDirectCallee();
  if (callee == nullptr || call->getNumArgs() != 2) {
    return std::nullopt;
  }
  const Expr *ad = AddressedBy(call->getArg(1)->IgnoreParenCasts());
  const MemberExpr *m = ad == nullptr ? nullptr : MemberOf(ad);
  if (m == nullptr || NameOfField(FieldOf(m)) != kFlags) {
    return std::nullopt;
  }
  const Expr *base = m->getBase()->IgnoreParenImpCasts();
  while (const MemberExpr *bm = MemberOf(base)) {
    base = bm->getBase()->IgnoreParenImpCasts();
  }
  if (NamedVariable(base) == nullptr) {
    return std::nullopt;
  }
  const auto *named =
      llvm::dyn_cast<DeclRefExpr>(call->getArg(0)->IgnoreParenCasts());
  std::optional<BitOp> op = BitOpOf(NameOf(callee));
  std::optional<int64_t> number = ConstantOf(call->getArg(0), ctx);
  if (!op.has_value() || named == nullptr || !number.has_value()) {
    return std::nullopt;
  }
  op->bit = named->getDecl()->getName();
  op->number = *number;
  return op;
}

// ---- Sensitive functions, unions & end-specific Layer 0 rules ----

absl::flat_hash_map<std::string, const FunctionDecl *> CollectCallerDefs(
    std::span<ASTContext *const> callers) {
  absl::flat_hash_map<std::string, const FunctionDecl *> defs;
  for (ASTContext *ctx : callers) {
    for (const Decl *d : ctx->getTranslationUnitDecl()->decls()) {
      const auto *f = llvm::dyn_cast<FunctionDecl>(d);
      if (f != nullptr && f->hasBody()) {
        defs[std::string(NameOf(f))] = f;
      }
    }
  }
  return defs;
}

bool ParamRelevantForSensitivity(const TrackedTypes &types, QualType t) {
  if (types.IsTracked(t) || IsVoidPtrType(t)) {
    return true;
  }
  const RecordDecl *r = t->isPointerType() ? RecordOf(t->getPointeeType())
                                           : nullptr;
  return r != nullptr && IsIomapCtxRecord(r->getName());
}

bool ScanSensitiveStmt(
    const Stmt *absl_nonnull s, const FuseFunction *absl_nonnull f,
    const FuseProgram &prog, const TrackedTypes &types,
    absl::flat_hash_map<const FuseFunction *,
                        std::vector<const FuseFunction *>> &rev_calls,
    std::optional<int64_t> &finished_bit, bool &direct_core) {
  const ASTContext &ctx = f->decl->getASTContext();
  if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
    direct_core |= IsEndCall(call);
    if (std::optional<BitOp> op = FlagOp(call, ctx);
        op.has_value() && op->bit == kFinished) {
      finished_bit = op->number;
    }
    if (const FuseFunction *callee = prog.Ours(call->getDirectCallee())) {
      rev_calls[callee].push_back(f);
      return false;
    }
    return call->getDirectCallee() == nullptr &&
           absl::c_any_of(call->arguments(), [&](const Expr *absl_nonnull a) {
             return IsArgsOrHolderPtr(types, a->getType());
           });
  }
  const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
  if (assign == nullptr || !assign->isAssignmentOp()) {
    return false;
  }
  std::string lhs = NameOfLvalue(assign->getLHS()->IgnoreParenCasts());
  if (lhs == kReqArgs) {
    direct_core = true;
    return true;
  }
  return lhs == kArgsEnd;
}

bool VarInitHasSensitiveFn(
    const VarDecl *absl_nonnull v, const FuseProgram &prog,
    const absl::flat_hash_set<const FuseFunction *> &sensitive_fns) {
  if (!v->hasInit()) {
    return false;
  }
  Statements st;
  st.TraverseStmt(const_cast<Expr *>(v->getInit()));
  return absl::c_any_of(st.all, [&](const Stmt *absl_nonnull s) {
    const auto *ref = llvm::dyn_cast<DeclRefExpr>(s);
    const FuseFunction *ff =
        ref == nullptr
            ? nullptr
            : prog.Ours(llvm::dyn_cast<FunctionDecl>(ref->getDecl()));
    return ff != nullptr && sensitive_fns.contains(ff);
  });
}

void PropagateReaches(
    const absl::flat_hash_map<const FuseFunction *,
                              std::vector<const FuseFunction *>> &rev_calls,
    std::vector<const FuseFunction *> &work,
    absl::flat_hash_set<const FuseFunction *> &reaches) {
  while (!work.empty()) {
    const FuseFunction *cur = work.back();
    work.pop_back();
    auto it = rev_calls.find(cur);
    if (it == rev_calls.end()) {
      continue;
    }
    for (const FuseFunction *caller : it->second) {
      if (reaches.insert(caller).second) {
        work.push_back(caller);
      }
    }
  }
}

void SeedSensitiveFns(
    const FuseProgram &prog, const TrackedTypes &types,
    absl::flat_hash_map<const FuseFunction *,
                        std::vector<const FuseFunction *>> &rev_calls,
    absl::flat_hash_set<const FuseFunction *> &reaches,
    absl::flat_hash_set<const FuseFunction *> &direct_core_fns,
    std::vector<const FuseFunction *> &work,
    std::optional<int64_t> &finished_bit) {
  for (const auto &fp : prog.functions()) {
    const FuseFunction *f = fp.get();
    bool seed = false;
    bool core = false;
    for (const Stmt *s : f->stmts) {
      seed |= ScanSensitiveStmt(s, f, prog, types, rev_calls, finished_bit,
                                core);
    }
    if (core) {
      direct_core_fns.insert(f);
      seed = true;
    }
    if (seed) {
      reaches.insert(f);
      work.push_back(f);
    }
  }
}

void BuildSensitiveAndTables(
    const FuseProgram &prog, const TrackedTypes &types,
    absl::flat_hash_set<const FuseFunction *> &sensitive_fns,
    absl::flat_hash_set<const VarDecl *> &cb_table_vars,
    std::optional<int64_t> &finished_bit) {
  absl::flat_hash_map<const FuseFunction *, std::vector<const FuseFunction *>>
      rev_calls;
  absl::flat_hash_set<const FuseFunction *> reaches;
  absl::flat_hash_set<const FuseFunction *> direct_core_fns;
  std::vector<const FuseFunction *> work;
  SeedSensitiveFns(prog, types, rev_calls, reaches, direct_core_fns, work,
                   finished_bit);
  PropagateReaches(rev_calls, work, reaches);
  for (const FuseFunction *f : reaches) {
    bool relevant =
        direct_core_fns.contains(f) ||
        absl::c_any_of(f->decl->parameters(),
                       [&](const ParmVarDecl *absl_nonnull p) {
                         return ParamRelevantForSensitivity(types,
                                                            p->getType());
                       });
    if (relevant) {
      sensitive_fns.insert(f);
    }
  }
  for (const VarDecl *v : prog.variables()) {
    if (!IsDiscardedGlobal(v) &&
        (types.InfoOfType(v->getType()).has_cb_table ||
         VarInitHasSensitiveFn(v, prog, sensitive_fns))) {
      cb_table_vars.insert(v->getCanonicalDecl());
    }
  }
}

void ScanRecordEndOffsets(
    const RecordDecl *absl_nonnull r, int64_t base,
    std::vector<std::pair<const RecordDecl *, int64_t>> &work, int64_t &best) {
  for (const FieldDecl *f : r->fields()) {
    int64_t off = base + OffsetOf(f);
    if (std::string_view(r->getName()) == kFuseArgs && f->getName() == "end") {
      best = best < 0 ? off : std::min(best, off);
      continue;
    }
    if (!f->getType()->isPointerType()) {
      if (const RecordDecl *sr = RecordOf(f->getType())) {
        work.emplace_back(sr->getDefinition(), off);
      }
    }
  }
}

int64_t MinEndOffsetIn(const RecordDecl *absl_nonnull rec) {
  int64_t best = -1;
  std::vector<std::pair<const RecordDecl *, int64_t>> work = {{rec, 0}};
  while (!work.empty()) {
    auto [r, base] = work.back();
    work.pop_back();
    ScanRecordEndOffsets(r, base, work, best);
  }
  return best;
}

void CheckOneUnion(const RecordDecl *absl_nonnull def,
                   const TrackedTypes &types,
                   std::vector<std::pair<std::string, std::string>> &refusals) {
  TrackedTypeInfo info = types.InfoOfRecord(def);
  if (info.mask() == 0) {
    return;
  }
  std::string name = def->getNameAsString();
  if ((info.ptr_mask | (info.val_mask & ~(uint32_t{1} << kArgsBit))) != 0) {
    refusals.emplace_back(
        "fs/fuse", absl::StrCat("union ", name, " holds a tracked req or owner"));
    return;
  }
  int64_t min_end = MinEndOffsetIn(def);
  int args_members = 0;
  const ASTContext &ctx = def->getASTContext();
  for (const FieldDecl *f : def->fields()) {
    if (types.HasValBit(f->getType(), kArgsBit)) {
      if (++args_members > 1) {
        refusals.emplace_back(
            "fs/fuse",
            absl::StrCat("union ", name, " has multiple fuse_args members"));
      }
      continue;
    }
    if (SizeOf(f->getType(), ctx) > min_end) {
      refusals.emplace_back(
          "fs/fuse", absl::StrCat("union ", name,
                                  " has a sibling overlapping fuse_args.end"));
    }
  }
}

void CheckUnions(const TrackedTypes &types,
                 std::vector<std::pair<std::string, std::string>> &refusals) {
  absl::btree_set<std::string> seen;
  for (const RecordDecl *def : types.all_records()) {
    if (def->isUnion() && seen.insert(RecordKey(def)).second) {
      CheckOneUnion(def, types, refusals);
    }
  }
}

bool IsHarmlessBitopStmt(const Stmt *absl_nonnull s) {
  if (const FunctionDecl *cf = CalleeOf(s);
      cf != nullptr && NameOf(cf) == "__builtin_constant_p") {
    return true;
  }
  const auto *cmp = llvm::dyn_cast<BinaryOperator>(s);
  return cmp != nullptr && cmp->isEqualityOp() &&
         FieldAt(cmp->getLHS()) == kFlags;
}

bool IsCanonicalEndAssign(const BinaryOperator *absl_nonnull bin) {
  if (bin->getOpcode() != clang::BO_Assign ||
      NameOfLvalue(bin->getLHS()->IgnoreParenCasts()) != kArgsEnd ||
      !IsPlainLvalueChain(bin->getLHS())) {
    return false;
  }
  const Expr *rhs = bin->getRHS()->IgnoreParenCasts();
  if (const Expr *ad = AddressedBy(rhs)) {
    rhs = ad->IgnoreParenCasts();
  }
  const auto *ref = llvm::dyn_cast<DeclRefExpr>(rhs);
  return ref != nullptr && llvm::isa<FunctionDecl>(ref->getDecl());
}

bool IsCanonicalEndCall(const CallExpr *absl_nonnull call) {
  return IsEndCall(call) && IsPlainLvalueChain(call->getCallee()) &&
         absl::c_all_of(call->arguments(), [](const Expr *absl_nonnull a) {
           return IsPlainLvalueChain(a) ||
                  llvm::isa<clang::IntegerLiteral>(a->IgnoreParenCasts());
         });
}

bool IsCanonicalPayloadAssign(const BinaryOperator *absl_nonnull bin,
                              const TrackedTypes &types,
                              const ASTContext &ctx) {
  if (bin->getOpcode() != clang::BO_Assign ||
      types.IsTracked(bin->getLHS()->getType())) {
    return false;
  }
  const auto *cast =
      llvm::dyn_cast<CastExpr>(bin->getRHS()->IgnoreParenImpCasts());
  if (cast == nullptr || !IsVoidPtrType(cast->getType())) {
    return false;
  }
  const auto *add =
      llvm::dyn_cast<BinaryOperator>(cast->getSubExpr()->IgnoreParenCasts());
  if (add == nullptr || add->getOpcode() != clang::BO_Add ||
      !IsArgsOrHolderPtr(types, add->getLHS()->getType()) ||
      !IsPlainLvalueChain(add->getLHS())) {
    return false;
  }
  std::optional<int64_t> k = ConstantOf(add->getRHS(), ctx);
  return k.has_value() && *k >= 1;
}

bool IsFullZeroMemset(const CallExpr *absl_nonnull call,
                      const TrackedTypes &types, const ASTContext &ctx) {
  const FunctionDecl *cf = call->getDirectCallee();
  if (cf == nullptr || !IsMemsetName(NameOf(cf)) ||
      call->getNumArgs() < kMemsetMinArgs) {
    return false;
  }
  const Expr *dst = call->getArg(0)->IgnoreParenCasts();
  const Expr *ad = AddressedBy(dst);
  QualType dt = dst->getType();
  if (!(IsArgsOrHolderPtr(types, dt) || IsReqOwnerType(types, dt)) ||
      !IsPlainLvalueChain(ad != nullptr ? ad : dst)) {
    return false;
  }
  std::optional<int64_t> fill = ConstantOf(call->getArg(1), ctx);
  std::optional<int64_t> len = ConstantOf(call->getArg(2), ctx);
  return fill == 0 && len.has_value() &&
         *len >= SizeOf(dt->getPointeeType(), ctx);
}

bool IsAllowedNullProjection(const ConditionalOperator *absl_nonnull cond,
                             const ASTContext &ctx) {
  if (!IsNullExpr(cond->getFalseExpr(), ctx)) {
    return false;
  }
  const Expr *addr = AddressedBy(cond->getTrueExpr()->IgnoreParenCasts());
  const MemberExpr *m = addr == nullptr ? nullptr : MemberOf(addr);
  while (m != nullptr && !m->isArrow()) {
    m = MemberOf(m->getBase()->IgnoreParenCasts());
  }
  if (m == nullptr) {
    return false;
  }
  const VarDecl *base = NamedVariable(m->getBase()->IgnoreParenCasts());
  return base != nullptr &&
         base == NamedVariable(cond->getCond()->IgnoreParenCasts());
}

struct EndGateOut {
  std::vector<std::pair<std::string, std::string>> refusals = {};
  absl::btree_set<std::pair<std::string, int64_t>> cleared_bits = {};
  std::vector<const FuseFunction *> end_callers = {};
  absl::flat_hash_set<const FuseFunction *> req_args_writers = {};
};

std::string CheckEndInitList(const InitListExpr *absl_nonnull init,
                             const TrackedTypes &types, const ASTContext &ctx) {
  if (!init->isSemanticForm()) {
    return "";
  }
  if (IsRecord(init->getType(), kFuseArgs) &&
      !IsNullExpr(FieldsOf(init).at("end"), ctx)) {
    return absl::StrCat("fuse_args initialised with non-null end",
                        LocationText(init, ctx));
  }
  if (!IsArgsOwnerVal(types, init->getType())) {
    return "";
  }
  for (const auto &[_, fe] : FieldsOf(init)) {
    if (IsArgsOrHolderPtr(types, fe->getType()) && !IsNullExpr(fe, ctx)) {
      return absl::StrCat("args owner initialised with non-null args",
                          LocationText(init, ctx));
    }
  }
  return "";
}

std::string CheckEndAddrOf(const UnaryOperator *absl_nonnull u,
                           const TrackedTypes &types, const ASTContext &ctx) {
  const Expr *sub = u->getSubExpr()->IgnoreParens();
  if (const MemberExpr *m = MemberOf(sub)) {
    std::string fn = NameOfField(FieldOf(m));
    if (fn == kArgsEnd || fn == kReqArgs) {
      return absl::StrCat("takes address of ", fn, LocationText(u, ctx));
    }
  }
  if (const VarDecl *vd = NamedVariable(sub);
      vd != nullptr && types.IsNonCbTracked(vd->getType()) &&
      vd->getType()->isPointerType()) {
    return absl::StrCat("takes address of tracked pointer variable",
                        LocationText(u, ctx));
  }
  return "";
}

std::string CheckEndMember(const MemberExpr *absl_nonnull m,
                           const TrackedTypes &types, const ASTContext &ctx) {
  std::string fn = NameOfField(FieldOf(m));
  if (fn == kFlags) {
    return absl::StrCat("direct access to fuse_req.flags",
                        LocationText(m, ctx));
  }
  if (IsArgsOwnerVal(types, m->getType())) {
    return absl::StrCat("by-value embedded args owner ", fn,
                        LocationText(m, ctx));
  }
  return "";
}

std::string CheckEndAssign(
    const BinaryOperator *absl_nonnull bin, const FuseFunction &f,
    absl::flat_hash_set<const FuseFunction *> &req_args_writers) {
  std::string lhs = NameOfLvalue(bin->getLHS()->IgnoreParenCasts());
  if (lhs == kArgsEnd) {
    return absl::StrCat("non-constant or null RHS stored to fuse_args.end",
                        LocationText(bin, f.decl->getASTContext()));
  }
  if (lhs == kReqArgs) {
    req_args_writers.insert(&f);
  }
  return "";
}

std::string CheckEndDomainStmt(
    const Stmt *absl_nonnull s, const FuseFunction &f,
    const TrackedTypes &types,
    absl::flat_hash_set<const FuseFunction *> &req_args_writers) {
  const ASTContext &ctx = f.decl->getASTContext();
  if (const auto *init = llvm::dyn_cast<InitListExpr>(s)) {
    return CheckEndInitList(init, types, ctx);
  }
  if (const auto *m = llvm::dyn_cast<MemberExpr>(s)) {
    return CheckEndMember(m, types, ctx);
  }
  if (const auto *u = llvm::dyn_cast<UnaryOperator>(s);
      u != nullptr && u->getOpcode() == clang::UO_AddrOf) {
    return CheckEndAddrOf(u, types, ctx);
  }
  if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
      bin != nullptr && bin->getOpcode() == clang::BO_Assign) {
    return CheckEndAssign(bin, f, req_args_writers);
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(s);
      call != nullptr && call->getDirectCallee() == nullptr &&
      absl::c_any_of(call->arguments(), [&](const Expr *absl_nonnull a) {
        return IsArgsOrHolderPtr(types, a->getType());
      })) {
    return absl::StrCat("indirect call on tracked object",
                        LocationText(call, ctx));
  }
  if (const auto *co = llvm::dyn_cast<ConditionalOperator>(s);
      co != nullptr && types.IsTracked(co->getType()) &&
      !IsAllowedNullProjection(co, ctx)) {
    return absl::StrCat("disallowed ternary on tracked type",
                        LocationText(co, ctx));
  }
  return "";
}

bool IsAllowedEndMemberUse(const MemberExpr *absl_nonnull m,
                           const ParentMap &parent) {
  const Stmt *p = ParentPast(m, parent);
  if (llvm::isa<clang::IfStmt>(p)) {
    return true;
  }
  if (const auto *bin = llvm::dyn_cast<BinaryOperator>(p)) {
    return bin->getOpcode() == clang::BO_Assign &&
           bin->getLHS()->IgnoreParenImpCasts() == m;
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(p)) {
    return IsEndCall(call);
  }
  return false;
}

void CheckEndFieldUsesInFn(const FuseFunction &f, EndGateOut &out) {
  const ASTContext &ctx = f.decl->getASTContext();
  ParentCollector pc;
  pc.TraverseStmt(const_cast<Stmt *>(f.decl->getBody()));
  bool calls_end = false;
  for (const Stmt *s : f.stmts) {
    if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
      calls_end |= IsEndCall(call);
      if (std::optional<BitOp> op = FlagOp(call, ctx);
          op.has_value() && op->to == false) {
        out.cleared_bits.insert({f.where, op->number});
      }
    }
    if (const auto *m = llvm::dyn_cast<MemberExpr>(s);
        m != nullptr && NameOfField(FieldOf(m)) == kArgsEnd &&
        !IsAllowedEndMemberUse(m, pc.parent)) {
      out.refusals.emplace_back(
          f.where,
          absl::StrCat("disallowed use of fuse_args.end", LocationText(m, ctx)));
    }
  }
  if (calls_end) {
    out.end_callers.push_back(&f);
  }
}

void CheckEndFieldUsesAndCollect(const FuseProgram &prog, EndGateOut &out) {
  for (const auto &fp : prog.functions()) {
    CheckEndFieldUsesInFn(*fp, out);
  }
}

bool MatchEndDomainIdiom(const Stmt *absl_nonnull s, const ASTContext &ctx,
                         const TrackedTypes &types,
                         absl::btree_set<std::string> &pdu_cast_targets) {
  if (IsHarmlessBitopStmt(s)) {
    return true;
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
    return FlagOp(call, ctx).has_value() || IsCanonicalEndCall(call) ||
           IsFullZeroMemset(call, types, ctx);
  }
  if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s)) {
    return IsCanonicalEndAssign(bin) ||
           IsCanonicalPayloadAssign(bin, types, ctx);
  }
  const auto *cast = llvm::dyn_cast<CastExpr>(s);
  if (cast == nullptr || cast->getCastKind() != clang::CK_BitCast ||
      !IsReqOwnerType(types, cast->getType())) {
    return false;
  }
  const Expr *sub = cast->getSubExpr()->IgnoreParenImpCasts();
  const Expr *pdu = AddressedBy(sub);
  if (NameOfLvalue(pdu != nullptr ? pdu : sub) != "io_uring_cmd.pdu") {
    return false;
  }
  pdu_cast_targets.insert(
      RecordKey(cast->getType()->getPointeeType()->getAsRecordDecl()));
  return true;
}

EndGateOut RunEndOnceGate(
    const FuseProgram &prog, const TrackedTypes &types,
    const absl::flat_hash_map<std::string, const FunctionDecl *> &caller_defs,
    const absl::flat_hash_set<const FuseFunction *> &sensitive_fns,
    const absl::flat_hash_set<const VarDecl *> &cb_table_vars) {
  EndGateOut out;
  CheckUnions(types, out.refusals);

  absl::btree_set<std::string> pdu_cast_targets;
  SyntaxGateConfig cfg;
  cfg.opaque_slots = {"file.private_data", "fuse_req.ring_entry",
                      "iomap_read_folio_ctx.read_ctx",
                      "iomap_writepage_ctx.wb_ctx"};
  cfg.allow_unconverted_field_addr = true;
  cfg.allow_cb_void_params = true;
  cfg.allow_verified_val_unions = true;
  cfg.allow_offsetof = false;
  cfg.allow_printk_roots = uint32_t{1} << kReqBit;
  cfg.allowed_external_prefixes = {"trace_", "refcount_", "list_",
                                   "__builtin_"};
  cfg.allowed_external_calls = {
      "INIT_LIST_HEAD", "rb_erase", "RB_CLEAR_NODE", "RB_EMPTY_NODE",
      "rb_link_node", "rb_insert_color", "init_waitqueue_head",
      "__init_waitqueue_head", "wake_up", "__wake_up", "__wake_up_sync",
      "prepare_to_wait_event", "finish_wait", "poll_wait", "waitqueue_active",
      "set_bit", "__set_bit", "clear_bit", "__clear_bit", "___clear_bit",
      "test_bit", "test_and_set_bit", "test_and_clear_bit",
      "__test_and_set_bit", "__test_and_clear_bit", "arch_test_bit",
      "generic_test_bit", "const_test_bit", "constant_test_bit",
      "variable_test_bit", "_test_bit", "instrument_atomic_read",
      "instrument_atomic_write", "instrument_atomic_read_write",
  };
  for (const auto &[name, _] : caller_defs) {
    cfg.caller_defs.insert(name);
  }
  cfg.sensitive_fns = sensitive_fns;
  cfg.cb_table_vars = cb_table_vars;

  auto is_idiom = [&](const Stmt *absl_nonnull s, const ASTContext &ctx) {
    return MatchEndDomainIdiom(s, ctx, types, pdu_cast_targets);
  };
  auto check_stmt = [&](const Stmt *absl_nonnull s, const FuseFunction &f) {
    return CheckEndDomainStmt(s, f, types, out.req_args_writers);
  };
  cfg.is_domain_idiom = is_idiom;
  cfg.check_domain_stmt = check_stmt;

  SyntaxGateResult gres = RunSyntaxGate(prog, types, cfg);
  for (const std::string &r : gres.refusals) {
    size_t sep = r.find(": ");
    out.refusals.emplace_back(r.substr(0, sep), r.substr(sep + 2));
  }
  if (pdu_cast_targets.size() > 1) {
    out.refusals.emplace_back(
        "fs/fuse", "io_uring_cmd.pdu cast to multiple types");
  }
  CheckEndFieldUsesAndCollect(prog, out);
  return out;
}

const VarDecl *absl_nullable ReqVarOfArg(const Expr *absl_nonnull arg) {
  const Expr *a = arg->IgnoreParenCasts();
  const VarDecl *v = NamedVariable(a);
  if (v == nullptr) {
    if (const Expr *ad = AddressedBy(a)) {
      if (const MemberExpr *m = MemberOf(ad)) {
        v = NamedVariable(m->getBase()->IgnoreParenCasts());
      }
    }
  }
  return (v != nullptr && IsFuseReqPtr(v->getType())) ? v : nullptr;
}

// ---- Layer 1: End-Caller CFG Dominator + 3-Bit Lattice (R1.1..R1.2) ----

struct EndReqBits {
  bool gated = false;  // meet = &&
  bool ended = false;  // join = ||
  bool freed = false;  // join = ||
  bool operator==(const EndReqBits &) const = default;
};

struct EndState {
  absl::btree_map<const VarDecl *, EndReqBits> reqs = {};
  const VarDecl *absl_nullable last_gate_req = nullptr;
  const Expr *absl_nullable last_gate_expr = nullptr;
  bool operator==(const EndState &) const = default;
};

bool JoinEndStates(EndState &dst, const EndState &src) {
  EndState out;
  absl::btree_set<const VarDecl *> keys;
  for (const auto &[k, _] : dst.reqs) {
    keys.insert(k);
  }
  for (const auto &[k, _] : src.reqs) {
    keys.insert(k);
  }
  auto bits_of = [](const EndState &s, const VarDecl *absl_nonnull k) {
    auto it = s.reqs.find(k);
    return it == s.reqs.end() ? EndReqBits{} : it->second;
  };
  for (const VarDecl *k : keys) {
    EndReqBits ra = bits_of(dst, k);
    EndReqBits rb = bits_of(src, k);
    out.reqs[k] = {
        .gated = static_cast<bool>(int{ra.gated} & int{rb.gated}),
        .ended = static_cast<bool>(int{ra.ended} | int{rb.ended}),
        .freed = static_cast<bool>(int{ra.freed} | int{rb.freed}),
    };
  }
  if (out == dst) {
    return false;
  }
  dst = std::move(out);
  return true;
}

bool CallFreesReqArg(
    const FunctionDecl *absl_nonnull callee, unsigned i,
    const FuseProgram &prog,
    const absl::flat_hash_map<const FuseFunction *, std::vector<bool>>
        &frees_req) {
  std::string_view name = NameOf(callee);
  if (name == "kfree" || name == "kmem_cache_free") {
    return true;
  }
  const FuseFunction *cf = prog.Ours(callee);
  return cf != nullptr && frees_req.at(cf)[i];
}

bool MarkFreedReqParamsInCall(
    const CallExpr *absl_nonnull call, const FuseProgram &prog,
    const absl::flat_hash_map<const FuseFunction *, std::vector<bool>> &res,
    std::vector<bool> &vec) {
  const FunctionDecl *callee = call->getDirectCallee();
  if (callee == nullptr) {
    return false;
  }
  bool changed = false;
  for (unsigned i = 0; i < call->getNumArgs(); ++i) {
    const auto *param = llvm::dyn_cast_or_null<ParmVarDecl>(
        NamedVariable(call->getArg(i)->IgnoreParenCasts()));
    if (param == nullptr || !IsFuseReqPtr(param->getType())) {
      continue;
    }
    unsigned p = param->getFunctionScopeIndex();
    if (!vec[p] && CallFreesReqArg(callee, i, prog, res)) {
      vec[p] = true;
      changed = true;
    }
  }
  return changed;
}

absl::flat_hash_map<const FuseFunction *, std::vector<bool>>
ComputeFreesReqSummaries(const FuseProgram &prog) {
  absl::flat_hash_map<const FuseFunction *, std::vector<bool>> res;
  for (const auto &f : prog.functions()) {
    res[f.get()].assign(f->decl->getNumParams(), false);
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (const auto &fp : prog.functions()) {
      auto &vec = res[fp.get()];
      for (const Stmt *s : fp->stmts) {
        if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
          changed |= MarkFreedReqParamsInCall(call, prog, res, vec);
        }
      }
    }
  }
  return res;
}

std::optional<std::string> CheckDirectEndCall(const CallExpr *absl_nonnull call,
                                              EndState &st) {
  const MemberExpr *em = MemberOf(call->getCallee()->IgnoreParenImpCasts());
  const MemberExpr *am = MemberOf(em->getBase()->IgnoreParenCasts());
  const VarDecl *req_root =
      (am != nullptr && NameOfField(FieldOf(am)) == kReqArgs)
          ? NamedVariable(am->getBase()->IgnoreParenCasts())
          : nullptr;
  if (req_root == nullptr) {
    return "calls end without a known fuse_req";
  }
  EndReqBits &bits = st.reqs[req_root];
  if (!bits.gated) {
    return "calls end without atomic FR_FINISHED gate";
  }
  if (bits.freed) {
    return "calls end after freeing fuse_req";
  }
  if (bits.ended) {
    return "may call end more than once";
  }
  bits.ended = true;
  return std::nullopt;
}

void RecordFinishedGate(const CallExpr *absl_nonnull call, int64_t finished_bit,
                        const ASTContext &ctx, EndState &st) {
  std::optional<BitOp> op = FlagOp(call, ctx);
  if (!op.has_value() || !op->atomic || !op->asks || op->to != true ||
      op->number != finished_bit) {
    return;
  }
  const auto *addr =
      llvm::cast<UnaryOperator>(call->getArg(1)->IgnoreParenCasts());
  const MemberExpr *m = MemberOf(addr->getSubExpr()->IgnoreParenCasts());
  st.last_gate_req = NamedVariable(m->getBase()->IgnoreParenCasts());
  st.last_gate_expr = call;
}

std::optional<std::string> StepEndCallerCall(
    const CallExpr *absl_nonnull call, int64_t finished_bit,
    const ASTContext &ctx, const FuseProgram &prog,
    const absl::flat_hash_set<const FuseFunction *> &end_callers,
    const absl::flat_hash_map<const FuseFunction *, std::vector<bool>>
        &frees_req,
    EndState &st) {
  RecordFinishedGate(call, finished_bit, ctx, st);
  if (IsEndCall(call)) {
    if (std::optional<std::string> err = CheckDirectEndCall(call, st)) {
      return err;
    }
  }
  const FunctionDecl *callee = call->getDirectCallee();
  if (callee == nullptr) {
    return std::nullopt;
  }
  if (const FuseFunction *cf = prog.Ours(callee);
      cf != nullptr && end_callers.contains(cf)) {
    return "calls another end caller or recurses";
  }
  for (unsigned i = 0; i < call->getNumArgs(); ++i) {
    const VarDecl *v = NamedVariable(call->getArg(i)->IgnoreParenCasts());
    if (v != nullptr && IsFuseReqPtr(v->getType()) &&
        CallFreesReqArg(callee, i, prog, frees_req)) {
      st.reqs[v].freed = true;
    }
  }
  return std::nullopt;
}

std::optional<std::string> StepEndCallerStmt(
    const Stmt *absl_nonnull s, int64_t finished_bit, const ASTContext &ctx,
    const FuseProgram &prog,
    const absl::flat_hash_set<const FuseFunction *> &end_callers,
    const absl::flat_hash_map<const FuseFunction *, std::vector<bool>>
        &frees_req,
    EndState &st) {
  if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
      bin != nullptr && bin->getOpcode() == clang::BO_Assign) {
    if (const VarDecl *lhs = NamedVariable(bin->getLHS()->IgnoreParenCasts());
        lhs != nullptr && IsFuseReqPtr(lhs->getType())) {
      st.reqs[lhs] = {};
    }
    return std::nullopt;
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
    return StepEndCallerCall(call, finished_bit, ctx, prog, end_callers,
                             frees_req, st);
  }
  return std::nullopt;
}

struct EndCallerRunner {
  int64_t finished_bit = 0;
  const ASTContext &ctx;
  const FuseProgram &prog;
  const absl::flat_hash_set<const FuseFunction *> &end_callers;
  const absl::flat_hash_map<const FuseFunction *, std::vector<bool>> &frees_req;
  std::optional<std::string> err = std::nullopt;

  void Step(const CFGBlock *absl_nonnull blk, EndState &st,
            absl::FunctionRef<void(const CFGBlock *absl_nullable,
                                   const EndState &)>
                push_edge) {
    if (err.has_value()) {
      return;
    }
    for (const Stmt *s : StmtsOfBlock(blk)) {
      if (err = StepEndCallerStmt(s, finished_bit, ctx, prog, end_callers,
                                  frees_req, st);
          err.has_value()) {
        return;
      }
    }
    const VarDecl *gated_on_false = nullptr;
    if (const auto *if_s =
            llvm::dyn_cast_or_null<clang::IfStmt>(blk->getTerminatorStmt());
        if_s != nullptr && st.last_gate_expr != nullptr &&
        if_s->getCond()->IgnoreParenCasts() ==
            st.last_gate_expr->IgnoreParenCasts()) {
      gated_on_false = st.last_gate_req;
    }
    size_t idx = 0;
    for (const clang::CFGBlock::AdjacentBlock &adj : blk->succs()) {
      size_t cur_idx = idx++;
      EndState edge = st;
      edge.last_gate_expr = nullptr;
      edge.last_gate_req = nullptr;
      if (cur_idx == 1 && gated_on_false != nullptr) {
        edge.reqs[gated_on_false].gated = true;
      }
      push_edge(adj.getReachableBlock(), edge);
    }
  }
};

std::optional<std::string> CheckEndCallerCfg(
    const FuseFunction &f, int64_t finished_bit, const FuseProgram &prog,
    const absl::flat_hash_set<const FuseFunction *> &end_callers,
    const absl::flat_hash_map<const FuseFunction *, std::vector<bool>>
        &frees_req) {
  std::unique_ptr<PathBody> body = PathBodyOf(f.decl);
  EndCallerRunner runner{.finished_bit = finished_bit,
                         .ctx = f.decl->getASTContext(),
                         .prog = prog,
                         .end_callers = end_callers,
                         .frees_req = frees_req};
  RunCfgWorklist<EndState>(
      *body->cfg, EndState{}, JoinEndStates,
      [&runner](const CFGBlock *absl_nonnull blk, EndState &st,
                absl::FunctionRef<void(const CFGBlock *absl_nullable,
                                       const EndState &)>
                    push_edge) { runner.Step(blk, st, push_edge); });
  return runner.err;
}

// ---- Layer 2: Send Funnels (R2.1..R2.3) ----

enum class PubEffect { kNoEscape, kAlwaysPublishOnce, kPublishIffTrue };

struct ReqSummary {
  bool returns_fresh_zero = false;
  std::optional<std::pair<unsigned, unsigned>> attaches_args = std::nullopt;
  std::vector<PubEffect> publish = {};
  bool operator==(const ReqSummary &) const = default;
};

enum class SignKind { kZero, kNonZero, kAny };

SignKind JoinSign(SignKind a, SignKind b) {
  return a == b ? a : SignKind::kAny;
}

SignKind EvalSign(const Expr *absl_nonnull e,
                  const absl::btree_map<const VarDecl *, SignKind> &scalar,
                  const ASTContext &ctx) {
  if (std::optional<int64_t> c = ConstantOf(e, ctx)) {
    return *c == 0 ? SignKind::kZero : SignKind::kNonZero;
  }
  if (const VarDecl *v = NamedVariable(e->IgnoreParenCasts())) {
    if (auto it = scalar.find(v); it != scalar.end()) {
      return it->second;
    }
  }
  return SignKind::kAny;
}

bool MatchPubIffCond(const CFGBlock *absl_nonnull blk,
                     const Expr *absl_nullable last_pub_expr, bool &negated) {
  const auto *if_s =
      llvm::dyn_cast_or_null<clang::IfStmt>(blk->getTerminatorStmt());
  if (if_s == nullptr || last_pub_expr == nullptr) {
    return false;
  }
  const Expr *u = if_s->getCond()->IgnoreParenCasts();
  negated = false;
  if (const auto *un = llvm::dyn_cast<UnaryOperator>(u);
      un != nullptr && un->getOpcode() == clang::UO_LNot) {
    negated = true;
    u = un->getSubExpr()->IgnoreParenCasts();
  }
  return u == last_pub_expr->IgnoreParenCasts();
}

bool IsReqPublishExtCall(std::string_view name) {
  return name.starts_with("list_add") || name.starts_with("list_move");
}

bool IsFreshZeroReqExpr(
    const Expr *absl_nonnull e, const ASTContext &ctx, const FuseProgram &prog,
    const TrackedTypes &types,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums) {
  const Expr *u = e->IgnoreParenCasts();
  if (const auto *call = llvm::dyn_cast<CallExpr>(u)) {
    const FunctionDecl *callee = call->getDirectCallee();
    if (callee != nullptr && AllocCallZeroed(call, callee, prog, ctx) == true) {
      return true;
    }
    const FuseFunction *cf = prog.Ours(callee);
    return cf != nullptr && sums.at(cf).returns_fresh_zero;
  }
  const auto *se = llvm::dyn_cast<StmtExpr>(u);
  return se != nullptr && AllocStmtExprZeroed(se, prog, types, ctx) == true;
}

struct AllocReqCfgState {
  absl::btree_set<const VarDecl *> fresh = {};
  bool operator==(const AllocReqCfgState &) const = default;
};

bool JoinAllocState(AllocReqCfgState &dst, const AllocReqCfgState &src) {
  AllocReqCfgState out;
  for (const VarDecl *k : dst.fresh) {
    if (src.fresh.contains(k)) {
      out.fresh.insert(k);
    }
  }
  if (out == dst) {
    return false;
  }
  dst = std::move(out);
  return true;
}

bool EvalFreshReqRhs(
    const Expr *absl_nonnull e, const ASTContext &ctx,
    const AllocReqCfgState &st, const FuseProgram &prog,
    const TrackedTypes &types,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums) {
  if (IsFreshZeroReqExpr(e, ctx, prog, types, sums)) {
    return true;
  }
  const VarDecl *v = NamedVariable(e->IgnoreParenCasts());
  return v != nullptr && st.fresh.contains(v);
}

void SetFreshReqVar(AllocReqCfgState &st, const VarDecl *absl_nonnull v,
                    bool is_fresh) {
  if (is_fresh) {
    st.fresh.insert(v);
  } else {
    st.fresh.erase(v);
  }
}

void StepAllocReqCall(
    const CallExpr *absl_nonnull call, const FuseProgram &prog,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums,
    AllocReqCfgState &st) {
  const FunctionDecl *callee = call->getDirectCallee();
  const FuseFunction *cf = prog.Ours(callee);
  for (unsigned i = 0; i < call->getNumArgs(); ++i) {
    const VarDecl *v = ReqVarOfArg(call->getArg(i));
    if (v == nullptr) {
      continue;
    }
    bool safe = (cf != nullptr)
                    ? (sums.at(cf).publish[i] == PubEffect::kNoEscape)
                    : (callee != nullptr &&
                       !IsReqPublishExtCall(NameOf(callee)));
    if (!safe) {
      st.fresh.erase(v);
    }
  }
}

bool StepAllocReqReturn(
    const ReturnStmt *absl_nonnull ret, const ASTContext &ctx,
    const AllocReqCfgState &st, const FuseProgram &prog,
    const TrackedTypes &types,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums,
    bool &saw_fresh_return) {
  const Expr *rv = ret->getRetValue()->IgnoreParenCasts();
  if (IsNullExpr(ret->getRetValue(), ctx)) {
    return true;
  }
  if (const auto *rcall = llvm::dyn_cast<CallExpr>(rv);
      rcall != nullptr && rcall->getDirectCallee() != nullptr &&
      NameOf(rcall->getDirectCallee()) == "ERR_PTR") {
    return true;
  }
  if (!EvalFreshReqRhs(ret->getRetValue(), ctx, st, prog, types, sums)) {
    return false;
  }
  saw_fresh_return = true;
  return true;
}

bool StepAllocReqStmt(
    const Stmt *absl_nonnull s, const ASTContext &ctx, const FuseProgram &prog,
    const TrackedTypes &types,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums,
    AllocReqCfgState &st, bool &saw_fresh_return) {
  if (const auto *ds = llvm::dyn_cast<DeclStmt>(s)) {
    for (const VarDecl *vd : VarDeclsOf(ds)) {
      if (IsFuseReqPtr(vd->getType()) && vd->hasInit()) {
        SetFreshReqVar(
            st, vd,
            EvalFreshReqRhs(vd->getInit(), ctx, st, prog, types, sums));
      }
    }
    return true;
  }
  if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
      bin != nullptr && bin->getOpcode() == clang::BO_Assign) {
    if (const VarDecl *v = NamedVariable(bin->getLHS()->IgnoreParenCasts());
        v != nullptr && IsFuseReqPtr(v->getType())) {
      SetFreshReqVar(
          st, v, EvalFreshReqRhs(bin->getRHS(), ctx, st, prog, types, sums));
    } else if (const VarDecl *v2 = ReqVarOfArg(bin->getRHS())) {
      st.fresh.erase(v2);
    }
    return true;
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
    StepAllocReqCall(call, prog, sums, st);
    return true;
  }
  if (const auto *ret = llvm::dyn_cast<ReturnStmt>(s)) {
    return StepAllocReqReturn(ret, ctx, st, prog, types, sums,
                              saw_fresh_return);
  }
  return true;
}

struct AllocReqRunner {
  const ASTContext &ctx;
  const FuseProgram &prog;
  const TrackedTypes &types;
  const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums;
  bool ok = true;
  bool saw_fresh_return = false;

  void Step(const CFGBlock *absl_nonnull blk, AllocReqCfgState &st,
            absl::FunctionRef<void(const CFGBlock *absl_nullable,
                                   const AllocReqCfgState &)>
                push_edge) {
    if (!ok) {
      return;
    }
    for (const Stmt *s : StmtsOfBlock(blk)) {
      if (!StepAllocReqStmt(s, ctx, prog, types, sums, st, saw_fresh_return)) {
        ok = false;
        return;
      }
    }
    for (const CFGBlock *succ : blk->succs()) {
      push_edge(succ, st);
    }
  }
};

bool ComputeReturnsFreshZeroReq(
    const FuseFunction &f, const FuseProgram &prog, const TrackedTypes &types,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums) {
  if (!IsFuseReqPtr(f.decl->getReturnType())) {
    return false;
  }
  std::unique_ptr<PathBody> body = PathBodyOf(f.decl);
  AllocReqRunner runner{.ctx = f.decl->getASTContext(),
                        .prog = prog,
                        .types = types,
                        .sums = sums};
  RunCfgWorklist<AllocReqCfgState>(
      *body->cfg, AllocReqCfgState{}, JoinAllocState,
      [&runner](const CFGBlock *absl_nonnull blk, AllocReqCfgState &st,
                absl::FunctionRef<void(const CFGBlock *absl_nullable,
                                       const AllocReqCfgState &)>
                    push_edge) { runner.Step(blk, st, push_edge); });
  return runner.ok && runner.saw_fresh_return;
}

struct PubCfgState {
  absl::btree_set<const VarDecl *> holds_param = {};
  int pub_count = 0;  // 0 or 1
  absl::btree_map<const VarDecl *, SignKind> scalar = {};
  const Expr *absl_nullable last_pub_expr = nullptr;
  absl::btree_set<const VarDecl *> pub_equiv = {};
  bool operator==(const PubCfgState &) const = default;
};

bool JoinPubState(PubCfgState &dst, const PubCfgState &src) {
  PubCfgState out;
  out.holds_param = dst.holds_param;
  out.holds_param.insert(src.holds_param.begin(), src.holds_param.end());
  out.pub_count = std::max(dst.pub_count, src.pub_count);
  for (const auto &[k, v] : dst.scalar) {
    if (src.scalar.contains(k)) {
      out.scalar[k] = JoinSign(v, src.scalar.at(k));
    }
  }
  for (const VarDecl *v : dst.pub_equiv) {
    if (src.pub_equiv.contains(v)) {
      out.pub_equiv.insert(v);
    }
  }
  if (out == dst) {
    return false;
  }
  dst = std::move(out);
  return true;
}

struct PubReturnFlags {
  bool saw_ret_zero_pub = false;
  bool saw_ret_nz_unpub = false;
  bool saw_ret_nz_pub = false;
  bool saw_void_pub = false;
};

bool IsParamReqExpr(const Expr *absl_nonnull e, const PubCfgState &st) {
  const VarDecl *v = ReqVarOfArg(e);
  return v != nullptr && st.holds_param.contains(v);
}

void MarkPubState(PubCfgState &st) {
  st.pub_count = 1;
  st.pub_equiv.clear();
}

void AssignPubVar(const VarDecl *absl_nonnull vd, const Expr *absl_nonnull rhs,
                  const ASTContext &ctx, PubCfgState &st) {
  if (IsFuseReqPtr(vd->getType())) {
    if (IsParamReqExpr(rhs, st)) {
      st.holds_param.insert(vd);
    } else {
      st.holds_param.erase(vd);
    }
  } else if (vd->getType()->isIntegralOrEnumerationType()) {
    SignKind sk = EvalSign(rhs, st.scalar, ctx);
    st.scalar[vd] = sk;
    if ((sk == SignKind::kZero && st.pub_count == 0) ||
        (sk == SignKind::kNonZero && st.pub_count == 1)) {
      st.pub_equiv.insert(vd);
    } else {
      st.pub_equiv.erase(vd);
    }
  }
}

void StepPubFuseArg(
    const CallExpr *absl_nonnull call, const FuseFunction *absl_nonnull cf,
    unsigned i,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums,
    const absl::flat_hash_set<const FuseFunction *> &end_callers,
    PubCfgState &st) {
  if (end_callers.contains(cf)) {
    MarkPubState(st);
    return;
  }
  PubEffect pe = sums.at(cf).publish[i];
  if (pe == PubEffect::kAlwaysPublishOnce) {
    MarkPubState(st);
  } else if (pe == PubEffect::kPublishIffTrue) {
    st.last_pub_expr = call;
  }
}

void StepPubCall(
    const CallExpr *absl_nonnull call, const FuseProgram &prog,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums,
    const absl::flat_hash_set<const FuseFunction *> &end_callers,
    PubCfgState &st) {
  const FunctionDecl *callee = call->getDirectCallee();
  const FuseFunction *cf = prog.Ours(callee);
  for (unsigned i = 0; i < call->getNumArgs(); ++i) {
    if (!IsParamReqExpr(call->getArg(i), st)) {
      continue;
    }
    if (cf != nullptr) {
      StepPubFuseArg(call, cf, i, sums, end_callers, st);
    } else if (callee == nullptr || IsReqPublishExtCall(NameOf(callee))) {
      MarkPubState(st);
    }
  }
}

void StepPubReturn(const ReturnStmt *absl_nonnull ret, const ASTContext &ctx,
                   const PubCfgState &st, PubReturnFlags &flags) {
  if (ret->getRetValue() == nullptr) {
    flags.saw_void_pub |= st.pub_count > 0;
    return;
  }
  if (st.last_pub_expr != nullptr &&
      ret->getRetValue()->IgnoreParenCasts() ==
          st.last_pub_expr->IgnoreParenCasts()) {
    flags.saw_ret_zero_pub |= st.pub_count > 0;
    flags.saw_ret_nz_pub = true;
    return;
  }
  if (const VarDecl *rv = NamedVariable(ret->getRetValue()->IgnoreParenCasts());
      rv != nullptr && st.pub_equiv.contains(rv)) {
    flags.saw_ret_nz_pub = true;
    return;
  }
  SignKind sk = EvalSign(ret->getRetValue(), st.scalar, ctx);
  if (sk != SignKind::kNonZero) {
    flags.saw_ret_zero_pub |= st.pub_count > 0;
  }
  if (sk != SignKind::kZero) {
    (st.pub_count > 0 ? flags.saw_ret_nz_pub : flags.saw_ret_nz_unpub) = true;
  }
}

void StepPubStmt(
    const Stmt *absl_nonnull s, const ASTContext &ctx, const FuseProgram &prog,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums,
    const absl::flat_hash_set<const FuseFunction *> &end_callers,
    PubCfgState &st, PubReturnFlags &flags) {
  if (const auto *ds = llvm::dyn_cast<DeclStmt>(s)) {
    for (const VarDecl *vd : VarDeclsOf(ds)) {
      if (vd->hasInit()) {
        AssignPubVar(vd, vd->getInit(), ctx, st);
      }
    }
    return;
  }
  if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
      bin != nullptr && bin->getOpcode() == clang::BO_Assign) {
    if (const VarDecl *lhs = NamedVariable(bin->getLHS()->IgnoreParenCasts())) {
      AssignPubVar(lhs, bin->getRHS(), ctx, st);
    } else if (IsParamReqExpr(bin->getRHS(), st)) {
      MarkPubState(st);
    }
    return;
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
    StepPubCall(call, prog, sums, end_callers, st);
  } else if (const auto *ret = llvm::dyn_cast<ReturnStmt>(s)) {
    StepPubReturn(ret, ctx, st, flags);
  }
}

struct PubEffectRunner {
  const FuseFunction &f;
  const CFGBlock &exit_blk;
  const FuseProgram &prog;
  const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums;
  const absl::flat_hash_set<const FuseFunction *> &end_callers;
  PubReturnFlags flags = {};

  void Step(const CFGBlock *absl_nonnull blk, PubCfgState &st,
            absl::FunctionRef<void(const CFGBlock *absl_nullable,
                                   const PubCfgState &)>
                push_edge) {
    const ASTContext &ctx = f.decl->getASTContext();
    for (const Stmt *s : StmtsOfBlock(blk)) {
      StepPubStmt(s, ctx, prog, sums, end_callers, st, flags);
    }
    if (blk == &exit_blk && f.decl->getReturnType()->isVoidType()) {
      flags.saw_void_pub |= st.pub_count > 0;
    }
    if (st.last_pub_expr != nullptr) {
      st.pub_count = 1;
      st.last_pub_expr = nullptr;
    }
    for (const CFGBlock *succ : blk->succs()) {
      push_edge(succ, st);
    }
  }
};

PubEffect ComputeParamPubEffect(
    const FuseFunction &f, unsigned param_idx, const FuseProgram &prog,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums,
    const absl::flat_hash_set<const FuseFunction *> &end_callers) {
  if (LocInTraceEvent(f.decl->getLocation(), f.decl->getASTContext())) {
    return PubEffect::kNoEscape;
  }
  std::unique_ptr<PathBody> body = PathBodyOf(f.decl);
  PubCfgState init;
  init.holds_param.insert(f.decl->getParamDecl(param_idx));
  PubEffectRunner runner{.f = f,
                         .exit_blk = body->cfg->getExit(),
                         .prog = prog,
                         .sums = sums,
                         .end_callers = end_callers};
  RunCfgWorklist<PubCfgState>(
      *body->cfg, init, JoinPubState,
      [&runner](const CFGBlock *absl_nonnull blk, PubCfgState &st,
                absl::FunctionRef<void(const CFGBlock *absl_nullable,
                                       const PubCfgState &)>
                    push_edge) { runner.Step(blk, st, push_edge); });
  if (f.decl->getReturnType()->isVoidType()) {
    return runner.flags.saw_void_pub ? PubEffect::kAlwaysPublishOnce
                                     : PubEffect::kNoEscape;
  }
  if (!runner.flags.saw_ret_zero_pub && !runner.flags.saw_ret_nz_pub) {
    return PubEffect::kNoEscape;
  }
  if (!runner.flags.saw_ret_zero_pub && !runner.flags.saw_ret_nz_unpub) {
    return PubEffect::kPublishIffTrue;
  }
  return PubEffect::kAlwaysPublishOnce;
}

std::optional<std::pair<unsigned, unsigned>> FindAttachesArgs(
    const FuseFunction &f) {
  std::optional<std::pair<unsigned, unsigned>> found;
  for (const Stmt *st : f.stmts) {
    const auto *bin = llvm::dyn_cast<BinaryOperator>(st);
    if (bin == nullptr || bin->getOpcode() != clang::BO_Assign) {
      continue;
    }
    const MemberExpr *m = MemberOf(bin->getLHS()->IgnoreParenCasts());
    if (m == nullptr || NameOfField(FieldOf(m)) != kReqArgs) {
      continue;
    }
    const auto *rp = llvm::dyn_cast_or_null<ParmVarDecl>(
        NamedVariable(m->getBase()->IgnoreParenCasts()));
    const auto *ap = llvm::dyn_cast_or_null<ParmVarDecl>(
        NamedVariable(bin->getRHS()->IgnoreParenCasts()));
    if (rp != nullptr && ap != nullptr) {
      found = {rp->getFunctionScopeIndex(), ap->getFunctionScopeIndex()};
    }
  }
  return found;
}

absl::flat_hash_map<const FuseFunction *, ReqSummary> ComputeReqSummaries(
    const FuseProgram &prog, const TrackedTypes &types,
    const absl::flat_hash_set<const FuseFunction *> &end_callers) {
  absl::flat_hash_map<const FuseFunction *, ReqSummary> sums;
  for (const auto &fp : prog.functions()) {
    ReqSummary &s = sums[fp.get()];
    s.publish.assign(fp->decl->getNumParams(), PubEffect::kNoEscape);
    s.attaches_args = FindAttachesArgs(*fp);
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (const auto &fp : prog.functions()) {
      ReqSummary next = sums[fp.get()];
      for (unsigned i = 0; i < fp->decl->getNumParams(); ++i) {
        if (IsFuseReqPtr(fp->decl->getParamDecl(i)->getType())) {
          next.publish[i] =
              ComputeParamPubEffect(*fp, i, prog, sums, end_callers);
        }
      }
      next.returns_fresh_zero =
          ComputeReturnsFreshZeroReq(*fp, prog, types, sums);
      if (next != sums[fp.get()]) {
        sums[fp.get()] = std::move(next);
        changed = true;
      }
    }
  }
  return sums;
}

enum class ReqSlotState {
  kNone,
  kFreshUnattached,
  kAttachedUnescaped,
  kPublishedOnce,
  kBad,
};

void PublishReqSlot(ReqSlotState &rs, int &sent_count) {
  if (rs == ReqSlotState::kFreshUnattached) {
    rs = ReqSlotState::kBad;
  } else if (rs == ReqSlotState::kAttachedUnescaped) {
    rs = ReqSlotState::kPublishedOnce;
    sent_count = std::min(2, sent_count + 1);
  }
}

struct FunnelCfgState {
  absl::btree_map<const VarDecl *, ReqSlotState> reqs = {};
  int sent_count = 0;  // 0, 1, 2 (MANY)
  absl::btree_map<const VarDecl *, SignKind> scalar = {};
  const Expr *absl_nullable last_pub_expr = nullptr;
  const VarDecl *absl_nullable last_pub_req = nullptr;
  const Expr *absl_nullable last_safe_call_expr = nullptr;
  absl::flat_hash_map<const VarDecl *, bool> safe_ret_var = {};
  bool operator==(const FunnelCfgState &) const = default;
};

bool JoinFunnelState(FunnelCfgState &dst, const FunnelCfgState &src) {
  FunnelCfgState out;
  absl::btree_set<const VarDecl *> rkeys;
  for (const auto &[k, _] : dst.reqs) {
    rkeys.insert(k);
  }
  for (const auto &[k, _] : src.reqs) {
    rkeys.insert(k);
  }
  auto slot_of = [](const FunnelCfgState &s, const VarDecl *absl_nonnull k) {
    auto it = s.reqs.find(k);
    return it == s.reqs.end() ? ReqSlotState::kNone : it->second;
  };
  for (const VarDecl *k : rkeys) {
    ReqSlotState sa = slot_of(dst, k);
    ReqSlotState sb = slot_of(src, k);
    out.reqs[k] = sa == sb ? sa : ReqSlotState::kBad;
  }
  out.sent_count = std::min(2, std::max(dst.sent_count, src.sent_count));
  for (const auto &[k, v] : dst.scalar) {
    if (src.scalar.contains(k)) {
      out.scalar[k] = JoinSign(v, src.scalar.at(k));
    }
  }
  out.safe_ret_var = IntersectCopy(dst.safe_ret_var, src.safe_ret_var);
  if (out == dst) {
    return false;
  }
  dst = std::move(out);
  return true;
}

struct FunnelResult {
  bool ok = false;
  bool may_run_on_error = false;
  std::string why = {};
};

struct FunnelCtx {
  const FuseProgram &prog;
  const TrackedTypes &types;
  const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums;
  const absl::flat_hash_set<const FuseFunction *> &end_callers;
  const absl::flat_hash_set<const FuseFunction *> &safe_funnels;
  const absl::flat_hash_set<const FuseFunction *> &unsafe_funnels;
  const ParmVarDecl *absl_nullable args_param = nullptr;
  const ASTContext &ctx;
};

void AssignFunnelVar(const VarDecl *absl_nonnull vd,
                     const Expr *absl_nonnull rhs, const FunnelCtx &fc,
                     FunnelCfgState &st) {
  if (IsFuseReqPtr(vd->getType())) {
    st.reqs[vd] = IsFreshZeroReqExpr(rhs, fc.ctx, fc.prog, fc.types, fc.sums)
                      ? ReqSlotState::kFreshUnattached
                      : ReqSlotState::kBad;
  } else if (vd->getType()->isIntegralOrEnumerationType()) {
    st.scalar[vd] = EvalSign(rhs, st.scalar, fc.ctx);
    st.safe_ret_var.erase(vd);
    if (st.last_safe_call_expr != nullptr &&
        rhs->IgnoreParenCasts() == st.last_safe_call_expr->IgnoreParenCasts()) {
      st.safe_ret_var[vd] = true;
    }
  }
}

std::optional<std::string> AttachArgsToReq(const Expr *absl_nonnull req_e,
                                           const Expr *absl_nonnull args_e,
                                           const FunnelCtx &fc,
                                           FunnelCfgState &st) {
  const VarDecl *r = NamedVariable(req_e->IgnoreParenCasts());
  const VarDecl *a = NamedVariable(args_e->IgnoreParenCasts());
  if (r == nullptr || a != fc.args_param ||
      st.reqs[r] != ReqSlotState::kFreshUnattached) {
    return "attaches args to non-fresh req or wrong args";
  }
  st.reqs[r] = ReqSlotState::kAttachedUnescaped;
  return std::nullopt;
}

std::optional<std::string> StepFunnelAssign(const BinaryOperator *absl_nonnull bin,
                                            const FunnelCtx &fc,
                                            FunnelCfgState &st) {
  if (NameOfLvalue(bin->getLHS()->IgnoreParenCasts()) == kReqArgs) {
    const MemberExpr *m = MemberOf(bin->getLHS()->IgnoreParenCasts());
    return AttachArgsToReq(m->getBase(), bin->getRHS(), fc, st);
  }
  if (const VarDecl *lhs = NamedVariable(bin->getLHS()->IgnoreParenCasts());
      lhs != nullptr && !lhs->hasGlobalStorage()) {
    AssignFunnelVar(lhs, bin->getRHS(), fc, st);
    return std::nullopt;
  }
  if (NamedVariable(bin->getRHS()->IgnoreParenCasts()) == fc.args_param) {
    return "args escapes via non-local store";
  }
  if (const VarDecl *r = ReqVarOfArg(bin->getRHS())) {
    if (st.reqs[r] == ReqSlotState::kPublishedOnce) {
      return "publishes req twice";
    }
    PublishReqSlot(st.reqs[r], st.sent_count);
  }
  return std::nullopt;
}

std::optional<std::string> StepFunnelFuseReqArg(
    const CallExpr *absl_nonnull call, const FuseFunction *absl_nonnull cf,
    unsigned i, const VarDecl *absl_nonnull r, const FunnelCtx &fc,
    FunnelCfgState &st) {
  ReqSlotState &rs = st.reqs[r];
  if (fc.end_callers.contains(cf)) {
    PublishReqSlot(rs, st.sent_count);
    return std::nullopt;
  }
  PubEffect pe = fc.sums.at(cf).publish[i];
  if (pe == PubEffect::kAlwaysPublishOnce) {
    PublishReqSlot(rs, st.sent_count);
  } else if (pe == PubEffect::kPublishIffTrue) {
    if (rs != ReqSlotState::kAttachedUnescaped) {
      return "publishes non-attached req";
    }
    st.last_pub_expr = call;
    st.last_pub_req = r;
  }
  return std::nullopt;
}

std::optional<std::string> StepFunnelReqArgs(
    const CallExpr *absl_nonnull call, const FunnelCtx &fc,
    FunnelCfgState &st) {
  const FunctionDecl *callee = call->getDirectCallee();
  const FuseFunction *cf = fc.prog.Ours(callee);
  for (unsigned i = 0; i < call->getNumArgs(); ++i) {
    const VarDecl *r = ReqVarOfArg(call->getArg(i));
    if (r == nullptr) {
      continue;
    }
    if (cf != nullptr) {
      if (std::optional<std::string> err =
              StepFunnelFuseReqArg(call, cf, i, r, fc, st)) {
        return err;
      }
    } else if (callee == nullptr || IsReqPublishExtCall(NameOf(callee))) {
      PublishReqSlot(st.reqs[r], st.sent_count);
    }
  }
  return std::nullopt;
}

std::optional<std::string> StepFunnelCall(const CallExpr *absl_nonnull call,
                                          const FunnelCtx &fc,
                                          FunnelCfgState &st) {
  if (st.last_pub_expr != nullptr) {
    st.reqs[st.last_pub_req] = ReqSlotState::kPublishedOnce;
    st.sent_count = std::min(2, st.sent_count + 1);
    st.last_pub_expr = nullptr;
    st.last_pub_req = nullptr;
  }
  if (IsEndCall(call)) {
    return "funnel calls end directly";
  }
  const FunctionDecl *callee = call->getDirectCallee();
  const FuseFunction *cf = fc.prog.Ours(callee);
  if (cf != nullptr &&
      (fc.safe_funnels.contains(cf) || fc.unsafe_funnels.contains(cf))) {
    if (st.sent_count > 0) {
      return "may send more than once";
    }
    st.sent_count = std::min(2, st.sent_count + 1);
    if (fc.safe_funnels.contains(cf)) {
      st.last_safe_call_expr = call;
    }
    return std::nullopt;
  }
  if (cf != nullptr) {
    if (std::optional<std::pair<unsigned, unsigned>> att =
            fc.sums.at(cf).attaches_args) {
      return AttachArgsToReq(call->getArg(att->first),
                             call->getArg(att->second), fc, st);
    }
  }
  if (cf == nullptr &&
      absl::c_any_of(call->arguments(), [&](const Expr *absl_nonnull arg) {
        return NamedVariable(arg->IgnoreParenCasts()) == fc.args_param;
      })) {
    return "args escapes to call";
  }
  return StepFunnelReqArgs(call, fc, st);
}

void StepFunnelReturn(const ReturnStmt *absl_nonnull ret, const FunnelCtx &fc,
                      const FunnelCfgState &st, bool &may_run_on_error) {
  if (st.last_safe_call_expr != nullptr &&
      ret->getRetValue()->IgnoreParenCasts() ==
          st.last_safe_call_expr->IgnoreParenCasts()) {
    return;
  }
  if (const VarDecl *rv = NamedVariable(ret->getRetValue()->IgnoreParenCasts());
      rv != nullptr && st.safe_ret_var.contains(rv)) {
    return;
  }
  if (EvalSign(ret->getRetValue(), st.scalar, fc.ctx) != SignKind::kZero &&
      st.sent_count > 0) {
    may_run_on_error = true;
  }
}

std::optional<std::string> StepFunnelStmt(const Stmt *absl_nonnull s,
                                          const FunnelCtx &fc,
                                          FunnelCfgState &st,
                                          bool &may_run_on_error) {
  if (const auto *ds = llvm::dyn_cast<DeclStmt>(s)) {
    for (const VarDecl *vd : VarDeclsOf(ds)) {
      if (vd->hasInit()) {
        AssignFunnelVar(vd, vd->getInit(), fc, st);
      }
    }
    return std::nullopt;
  }
  if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
      bin != nullptr && bin->getOpcode() == clang::BO_Assign) {
    return StepFunnelAssign(bin, fc, st);
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
    return StepFunnelCall(call, fc, st);
  }
  if (const auto *ret = llvm::dyn_cast<ReturnStmt>(s)) {
    StepFunnelReturn(ret, fc, st, may_run_on_error);
  }
  return std::nullopt;
}

struct FunnelRunner {
  const FunnelCtx &fc;
  bool may_run_on_error = false;
  std::optional<std::string> err = std::nullopt;

  static void PropagateEdges(
      const CFGBlock *absl_nonnull blk, const FunnelCfgState &st,
      absl::FunctionRef<void(const CFGBlock *absl_nullable,
                             const FunnelCfgState &)>
          push_edge) {
    bool cond_negated = false;
    bool cond_is_pub_iff = MatchPubIffCond(blk, st.last_pub_expr, cond_negated);
    size_t idx = 0;
    for (const clang::CFGBlock::AdjacentBlock &adj : blk->succs()) {
      size_t cur_idx = idx++;
      FunnelCfgState edge = st;
      if (edge.last_pub_expr != nullptr) {
        bool publish_edge = !cond_is_pub_iff ||
                            (cond_negated ? (cur_idx == 1) : (cur_idx == 0));
        if (publish_edge) {
          edge.reqs[edge.last_pub_req] = ReqSlotState::kPublishedOnce;
          edge.sent_count = std::min(2, edge.sent_count + 1);
        }
        edge.last_pub_expr = nullptr;
        edge.last_pub_req = nullptr;
      }
      push_edge(adj.getReachableBlock(), edge);
    }
  }

  void Step(const CFGBlock *absl_nonnull blk, FunnelCfgState &st,
            absl::FunctionRef<void(const CFGBlock *absl_nullable,
                                   const FunnelCfgState &)>
                push_edge) {
    if (err.has_value()) {
      return;
    }
    for (const Stmt *s : StmtsOfBlock(blk)) {
      if (err = StepFunnelStmt(s, fc, st, may_run_on_error); err.has_value()) {
        return;
      }
    }
    if (st.sent_count >= 2) {
      err = "may send more than once";
      return;
    }
    PropagateEdges(blk, st, push_edge);
  }
};

FunnelResult CheckFunnelCfg(
    const FuseFunction &f, const FuseProgram &prog, const TrackedTypes &types,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &sums,
    const absl::flat_hash_set<const FuseFunction *> &end_callers,
    const absl::flat_hash_set<const FuseFunction *> &safe_funnels,
    const absl::flat_hash_set<const FuseFunction *> &unsafe_funnels) {
  const ParmVarDecl *args_param = nullptr;
  for (const ParmVarDecl *p : f.decl->parameters()) {
    if (IsFuseArgsPtr(p->getType())) {
      args_param = p;
      break;
    }
  }
  FunnelCtx fc = {
      .prog = prog,
      .types = types,
      .sums = sums,
      .end_callers = end_callers,
      .safe_funnels = safe_funnels,
      .unsafe_funnels = unsafe_funnels,
      .args_param = args_param,
      .ctx = f.decl->getASTContext(),
  };
  std::unique_ptr<PathBody> body = PathBodyOf(f.decl);
  FunnelRunner runner{.fc = fc};
  RunCfgWorklist<FunnelCfgState>(
      *body->cfg, FunnelCfgState{}, JoinFunnelState,
      [&runner](const CFGBlock *absl_nonnull blk, FunnelCfgState &st,
                absl::FunctionRef<void(const CFGBlock *absl_nullable,
                                       const FunnelCfgState &)>
                    push_edge) { runner.Step(blk, st, push_edge); });
  if (runner.err.has_value()) {
    return {.ok = false, .why = std::move(*runner.err)};
  }
  return {.ok = true, .may_run_on_error = runner.may_run_on_error};
}

// ---- Layer 3: Summaries, Owner Invariants & External Callers (R3.1..R3.5) ----

enum class EndVal { kClean, kArmedOrUnknown };
enum class SentVal { kNotSent, kMaybeSentAsync, kSentAsync };
enum class OwnerEffect { kReadOnly, kPreservesClean, kConsumesOnce };

struct ObjKey {
  enum class Kind { kVar, kAlloc, kOwnerField, kOpaqueSlot, kListLoad };
  Kind kind = Kind::kVar;
  const void *absl_nullable ptr = nullptr;
  int parent_id = -1;
  std::string field = {};

  bool operator<(const ObjKey &o) const {
    if (kind != o.kind) {
      return kind < o.kind;
    }
    if (ptr != o.ptr) {
      return ptr < o.ptr;
    }
    if (parent_id != o.parent_id) {
      return parent_id < o.parent_id;
    }
    return field < o.field;
  }
};

struct ObjState {
  EndVal end = EndVal::kArmedOrUnknown;
  bool unique_fresh = false;         // meet = &&
  SentVal sent = SentVal::kNotSent;  // join = max
  bool last_ref_gated = false;       // meet = &&
  bool armed_in_fn = false;          // join = ||
  bool armed_unfreed = false;        // join = ||
  absl::btree_set<std::string> stored_clean_fields = {};  // join = union
  bool operator==(const ObjState &) const = default;
};

ObjState JoinObj(const ObjState &a, const ObjState &b) {
  absl::btree_set<std::string> scf = a.stored_clean_fields;
  scf.insert(b.stored_clean_fields.begin(), b.stored_clean_fields.end());
  return {
      .end = (a.end == EndVal::kClean && b.end == EndVal::kClean)
                 ? EndVal::kClean
                 : EndVal::kArmedOrUnknown,
      .unique_fresh =
          static_cast<bool>(int{a.unique_fresh} & int{b.unique_fresh}),
      .sent = static_cast<int>(a.sent) >= static_cast<int>(b.sent) ? a.sent
                                                                   : b.sent,
      .last_ref_gated =
          static_cast<bool>(int{a.last_ref_gated} & int{b.last_ref_gated}),
      .armed_in_fn = static_cast<bool>(int{a.armed_in_fn} | int{b.armed_in_fn}),
      .armed_unfreed =
          static_cast<bool>(int{a.armed_unfreed} | int{b.armed_unfreed}),
      .stored_clean_fields = std::move(scf),
  };
}

struct ParamSummary {
  bool needs_clean = false;
  bool arms = false;
  bool sends_sync = false;
  bool sends_async = false;
  bool may_send_async = false;
  bool frees = false;
  OwnerEffect owner_effect = OwnerEffect::kReadOnly;
  absl::btree_set<std::string> owner_dirty_fields = {};

  bool ReadOnly() const {
    return !needs_clean && !arms && !sends_async && !frees &&
           owner_effect == OwnerEffect::kReadOnly;
  }
  bool operator==(const ParamSummary &) const = default;
};

struct ArgsSummary {
  std::vector<ParamSummary> params = {};
  bool returns_fresh_clean_unique = false;
  bool operator==(const ArgsSummary &) const = default;
};

struct ExtCallerResult {
  bool ok = false;
  bool consumed = false;
  std::string why = {};
};

struct ExtStepOutcome {
  ExtCallerResult res = {};
  const FunctionDecl *absl_nullable needs_dep = nullptr;
};

bool ExtCallerCopiesCtx(const FunctionDecl *absl_nonnull ext_fn) {
  Statements stmts;
  stmts.TraverseStmt(const_cast<Stmt *>(ext_fn->getBody()));
  return absl::c_any_of(stmts.all, [](const Stmt *absl_nonnull s) {
    const auto *cast = llvm::dyn_cast<CastExpr>(s);
    const RecordDecl *r =
        cast != nullptr && cast->getCastKind() == clang::CK_LValueToRValue &&
                cast->getType()->isRecordType()
            ? RecordOf(cast->getType())
            : nullptr;
    return r != nullptr && IsIomapCtxRecord(r->getName());
  });
}

bool CallPassesIomapCtx(const CallExpr *absl_nonnull call) {
  return absl::c_any_of(call->arguments(), [](const Expr *absl_nonnull a) {
    QualType t = a->IgnoreParenCasts()->getType();
    const RecordDecl *r =
        t->isPointerType() ? RecordOf(t->getPointeeType()) : nullptr;
    return r != nullptr && IsIomapCtxRecord(r->getName());
  });
}

std::optional<ExtStepOutcome> StepExtDirectCall(
    const CallExpr *absl_nonnull call, const FunctionDecl *absl_nonnull callee,
    const absl::flat_hash_map<std::string, const FunctionDecl *> &caller_defs,
    const absl::flat_hash_map<const FunctionDecl *, ExtCallerResult> &memo,
    bool &consumed) {
  if (!CallPassesIomapCtx(call)) {
    return std::nullopt;
  }
  auto dit = caller_defs.find(std::string(NameOf(callee)));
  if (dit == caller_defs.end()) {
    return ExtStepOutcome{
        .res = {.ok = false,
                .why = absl::StrCat("external caller passes ctx to unknown ",
                                    NameOf(callee))}};
  }
  auto mit = memo.find(dit->second);
  if (mit == memo.end()) {
    return ExtStepOutcome{.needs_dep = dit->second};
  }
  if (mit->second.consumed) {
    if (consumed) {
      return ExtStepOutcome{
          .res = {.ok = false,
                  .why = "external caller consumes context twice"}};
    }
    consumed = true;
  }
  return std::nullopt;
}

std::optional<ExtStepOutcome> StepExtSlotCall(
    const CallExpr *absl_nonnull call,
    const absl::btree_map<std::string, OwnerEffect> &slot_effects,
    bool &consumed) {
  const MemberExpr *m = MemberOf(call->getCallee()->IgnoreParenImpCasts());
  if (m == nullptr) {
    return std::nullopt;
  }
  std::string slot = FieldOf(m)->getNameAsString();
  auto it = slot_effects.find(slot);
  if (it == slot_effects.end() || it->second == OwnerEffect::kReadOnly) {
    return std::nullopt;
  }
  if (it->second == OwnerEffect::kPreservesClean) {
    if (consumed) {
      return ExtStepOutcome{
          .res = {.ok = false,
                  .why = absl::StrCat("external caller calls ", slot,
                                      " after owner was consumed")}};
    }
    return std::nullopt;
  }
  if (consumed) {
    return ExtStepOutcome{
        .res = {.ok = false,
                .why = absl::StrCat("external caller may call ", slot,
                                    " more than once")}};
  }
  consumed = true;
  return std::nullopt;
}

struct ExtCallerRunner {
  const CFGBlock &exit_blk;
  const absl::btree_map<std::string, OwnerEffect> &slot_effects;
  const absl::flat_hash_map<std::string, const FunctionDecl *> &caller_defs;
  const absl::flat_hash_map<const FunctionDecl *, ExtCallerResult> &memo;
  bool exit_consumed = false;
  std::optional<ExtStepOutcome> abort = std::nullopt;

  void Step(const CFGBlock *absl_nonnull blk, bool &consumed,
            absl::FunctionRef<void(const CFGBlock *absl_nullable, const bool &)>
                push_edge) {
    if (abort.has_value()) {
      return;
    }
    for (const Stmt *s : StmtsOfBlock(blk)) {
      const auto *call = llvm::dyn_cast<CallExpr>(s);
      if (call == nullptr) {
        continue;
      }
      const FunctionDecl *callee = call->getDirectCallee();
      abort = callee != nullptr
                  ? StepExtDirectCall(call, callee, caller_defs, memo, consumed)
                  : StepExtSlotCall(call, slot_effects, consumed);
      if (abort.has_value()) {
        return;
      }
    }
    if (blk == &exit_blk) {
      exit_consumed |= consumed;
    }
    for (const CFGBlock *succ : blk->succs()) {
      push_edge(succ, consumed);
    }
  }
};

ExtStepOutcome StepSingleExtCaller(
    const FunctionDecl *absl_nonnull ext_fn,
    const absl::btree_map<std::string, OwnerEffect> &slot_effects,
    const absl::flat_hash_map<std::string, const FunctionDecl *> &caller_defs,
    const absl::flat_hash_map<const FunctionDecl *, ExtCallerResult> &memo) {
  if (ExtCallerCopiesCtx(ext_fn)) {
    return {.res = {.ok = false,
                    .why = "external caller copies callback context struct"}};
  }
  std::unique_ptr<PathBody> body = PathBodyOf(ext_fn);
  ExtCallerRunner runner{.exit_blk = body->cfg->getExit(),
                         .slot_effects = slot_effects,
                         .caller_defs = caller_defs,
                         .memo = memo};
  RunCfgWorklist<bool>(
      *body->cfg, false,
      [](bool &dst, const bool &src) {
        if (dst || !src) {
          return false;
        }
        dst = true;
        return true;
      },
      [&runner](const CFGBlock *absl_nonnull blk, bool &consumed,
                absl::FunctionRef<void(const CFGBlock *absl_nullable,
                                       const bool &)>
                    push_edge) { runner.Step(blk, consumed, push_edge); });
  if (runner.abort.has_value()) {
    return *runner.abort;
  }
  return {.res = {.ok = true, .consumed = runner.exit_consumed}};
}

ExtCallerResult VerifyExternalCaller(
    const FunctionDecl *absl_nonnull root_fn,
    const absl::btree_map<std::string, OwnerEffect> &slot_effects,
    const absl::flat_hash_map<std::string, const FunctionDecl *> &caller_defs) {
  absl::flat_hash_map<const FunctionDecl *, ExtCallerResult> memo;
  absl::flat_hash_set<const FunctionDecl *> active = {root_fn};
  std::vector<const FunctionDecl *> stack = {root_fn};
  while (!stack.empty()) {
    const FunctionDecl *fn = stack.back();
    ExtStepOutcome out =
        StepSingleExtCaller(fn, slot_effects, caller_defs, memo);
    if (out.needs_dep != nullptr) {
      if (!active.insert(out.needs_dep).second) {
        return {.ok = false, .why = "recursive external caller"};
      }
      stack.push_back(out.needs_dep);
      continue;
    }
    if (!out.res.ok) {
      return out.res;
    }
    memo[fn] = std::move(out.res);
    active.erase(fn);
    stack.pop_back();
  }
  return memo.at(root_fn);
}

const Expr *absl_nonnull StripExpectAndLNot(const Expr *absl_nonnull cond,
                                            bool &negated) {
  const Expr *u = cond->IgnoreParenCasts();
  if (const auto *be = llvm::dyn_cast<CallExpr>(u)) {
    const FunctionDecl *bf = be->getDirectCallee();
    if (bf != nullptr && NameOf(bf) == "__builtin_expect") {
      u = be->getArg(0)->IgnoreParenCasts();
    }
  }
  negated = false;
  for (const auto *un = llvm::dyn_cast<UnaryOperator>(u);
       un != nullptr && un->getOpcode() == clang::UO_LNot;
       un = llvm::dyn_cast<UnaryOperator>(u)) {
    negated = !negated;
    u = un->getSubExpr()->IgnoreParenCasts();
  }
  return u;
}

const Expr *absl_nonnull StripNonZeroComparison(const Expr *absl_nonnull u,
                                                const ASTContext &ctx,
                                                bool &nonzero_cmp) {
  const auto *eq = llvm::dyn_cast<BinaryOperator>(u);
  if (eq == nullptr || !eq->isComparisonOp()) {
    return u;
  }
  std::optional<int64_t> rhs_c = ConstantOf(eq->getRHS(), ctx);
  if (!rhs_c.has_value()) {
    return u;
  }
  nonzero_cmp = (eq->getOpcode() == clang::BO_EQ && *rhs_c != 0) ||
                (eq->getOpcode() == clang::BO_NE && *rhs_c == 0);
  return eq->getLHS()->IgnoreParenCasts();
}

std::string RecordKeyOfType(QualType t) {
  const RecordDecl *r = UnwrapType(t)->getAsRecordDecl();
  return r == nullptr ? "" : RecordKey(r);
}

struct FnCfgResult {
  ArgsSummary summary = {};
  std::vector<std::string> violations = {};
  absl::btree_set<std::string> disqualified_fields = {};
  absl::btree_set<std::string> new_armed_types = {};
};

class Layer3Analyzer {
 public:
  Layer3Analyzer(
      const FuseProgram &prog, const TrackedTypes &types,
      const absl::flat_hash_map<std::string, const FunctionDecl *> &caller_defs,
      const absl::flat_hash_set<const VarDecl *> &cb_table_vars,
      const absl::btree_set<std::string> &counted_fields,
      const absl::flat_hash_set<const FuseFunction *> &safe_funnels,
      const absl::flat_hash_set<const FuseFunction *> &unsafe_funnels)
      : prog_(prog),
        types_(types),
        caller_defs_(caller_defs),
        cb_table_vars_(cb_table_vars),
        counted_fields_(counted_fields),
        safe_funnels_(safe_funnels),
        unsafe_funnels_(unsafe_funnels) {}

  std::vector<std::pair<std::string, std::string>> Run() {
    InitCleanFieldsAndSummaries();
    RunFixedPoint();
    std::vector<std::pair<std::string, std::string>> refusals;
    for (const auto &f : prog_.functions()) {
      FuncAnalyzer fa(*this, *f, /*collect_violations=*/true);
      for (const std::string &v : fa.Run().violations) {
        refusals.emplace_back(f->where, v);
      }
    }
    CheckCtxTables(refusals);
    return refusals;
  }

 private:
  class FuncAnalyzer {
   public:
    FuncAnalyzer(const Layer3Analyzer &parent, const FuseFunction &f,
                 bool collect_violations)
        : parent_(parent),
          f_(f),
          ctx_(f.decl->getASTContext()),
          collect_violations_(collect_violations),
          nparams_(f.decl->getNumParams()),
          return_always_clean_unique_(
              IsArgsOrHolderPtr(parent.types_, f.decl->getReturnType())),
          param_owner_modified_(nparams_, false),
          param_owner_dirty_exit_(nparams_, false) {
      res_.summary.params.resize(nparams_);
    }

    FnCfgResult Run() {
      if (LocInTraceEvent(f_.decl->getLocation(), ctx_) ||
          parent_.safe_funnels_.contains(&f_) ||
          parent_.unsafe_funnels_.contains(&f_)) {
        return res_;
      }
      std::unique_ptr<PathBody> body = PathBodyOf(f_.decl);
      RunCfgWorklist<CfgState>(
          *body->cfg, SeedParams(),
          [this](CfgState &dst, const CfgState &src) {
            CfgState next = JoinCfg(dst, src);
            if (next == dst) {
              return false;
            }
            dst = std::move(next);
            return true;
          },
          [this, exit_blk = &body->cfg->getExit()](
              const CFGBlock *absl_nonnull blk, CfgState &st,
              absl::FunctionRef<void(const CFGBlock *absl_nullable,
                                     const CfgState &)>
                  push_edge) {
            for (const Stmt *s : StmtsOfBlock(blk)) {
              StepStmt(s, st);
            }
            if (blk == exit_blk) {
              CheckExitBlock(st);
            }
            PropagateEdges(blk, st, push_edge);
          });
      FinalizeSummary();
      return std::move(res_);
    }

   private:
    struct ObjMeta {
      ObjKey key = {};
      std::string record = {};
      std::string owner_field = {};
      bool is_stack_owner = false;
      int param_index = -1;
    };

    struct CfgState {
      absl::btree_map<int, ObjState> objs = {};
      absl::btree_map<const VarDecl *, int> var_obj = {};
      const Expr *absl_nullable last_ref_expr = nullptr;
      int last_ref_owner = -1;
      absl::flat_hash_map<const VarDecl *, int> async_err_var = {};
      const Expr *absl_nullable last_async_expr = nullptr;
      int last_async_obj = -1;
      absl::flat_hash_map<const VarDecl *, const VarDecl *> ctx_ops = {};
      absl::flat_hash_map<const VarDecl *, int> ctx_owner = {};
      bool operator==(const CfgState &) const = default;
    };

    struct MemberFrame {
      MemberFrame(const MemberExpr *absl_nonnull m_in, QualType t)
          : m(m_in), expr_type(t) {}
      const MemberExpr *absl_nonnull m;
      QualType expr_type;
    };

    struct BranchHints {
      int ref_gate_true = -1;
      int async_err_true = -1;
      int async_err_false = -1;
    };

    const ObjMeta &Meta(int id) const { return pool_[static_cast<size_t>(id)]; }

    bool IsCtxSlot(int id) const {
      return id >= 0 && Meta(id).key.kind == ObjKey::Kind::kOpaqueSlot &&
             IsIomapCtxSlot(Meta(id).key.field);
    }

    bool IsArmedType(const std::string &rk) const {
      return parent_.armed_types_.contains(rk);
    }

    void RecordArmedType(int id) {
      res_.new_armed_types.insert(Meta(id).record);
    }

    bool IsOwnerChild(int child, int parent) const {
      return child >= 0 && parent >= 0 &&
             Meta(child).key.kind == ObjKey::Kind::kOwnerField &&
             Meta(child).key.parent_id == parent;
    }

    int Intern(const ObjKey &k, std::string rec, std::string owner_f = "",
               bool stack_owner = false, int pidx = -1) {
      if (auto it = key_to_id_.find(k); it != key_to_id_.end()) {
        return it->second;
      }
      int id = static_cast<int>(pool_.size());
      key_to_id_[k] = id;
      pool_.push_back({.key = k,
                       .record = std::move(rec),
                       .owner_field = std::move(owner_f),
                       .is_stack_owner = stack_owner,
                       .param_index = pidx});
      return id;
    }

    CfgState JoinCfg(const CfgState &a, const CfgState &b) {
      CfgState out;
      out.objs = a.objs;
      for (const auto &[id, os] : b.objs) {
        if (auto it = out.objs.find(id); it != out.objs.end()) {
          it->second = JoinObj(it->second, os);
        } else {
          out.objs[id] = os;
        }
      }
      out.var_obj = a.var_obj;
      for (const auto &[v, ib] : b.var_obj) {
        auto it = out.var_obj.find(v);
        if (it == out.var_obj.end()) {
          out.var_obj[v] = ib;
          continue;
        }
        int ia = it->second;
        if (ia == ib) {
          continue;
        }
        if (ia >= 0 && ib >= 0) {
          int mid = Intern({.kind = ObjKey::Kind::kVar, .ptr = v},
                           RecordKeyOfType(v->getType()));
          ObjState joined = JoinObj(a.objs.at(ia), b.objs.at(ib));
          joined.unique_fresh = false;
          out.objs[mid] = std::move(joined);
          it->second = mid;
        } else {
          it->second = -1;
        }
      }
      out.async_err_var = IntersectCopy(a.async_err_var, b.async_err_var);
      out.ctx_ops = IntersectCopy(a.ctx_ops, b.ctx_ops);
      out.ctx_owner = IntersectCopy(a.ctx_owner, b.ctx_owner);
      return out;
    }

    CfgState SeedParams() {
      CfgState entry_st;
      for (unsigned i = 0; i < nparams_; ++i) {
        const ParmVarDecl *p = f_.decl->getParamDecl(i);
        if (!parent_.types_.IsNonCbTracked(p->getType())) {
          if (p->getType()->isPointerType()) {
            int id = Intern({.kind = ObjKey::Kind::kVar, .ptr = p}, "", "",
                            false, static_cast<int>(i));
            entry_st.var_obj[p] = id;
            entry_st.objs[id] = {};
          }
          continue;
        }
        std::string rk = RecordKeyOfType(p->getType());
        int id = Intern({.kind = ObjKey::Kind::kVar, .ptr = p}, rk, "", false,
                        static_cast<int>(i));
        entry_st.var_obj[p] = id;
        entry_st.objs[id] = {
            .end = IsArmedType(rk) ? EndVal::kArmedOrUnknown : EndVal::kClean};
      }
      return entry_st;
    }

    int ResolveListLoad(const ContainerOfInfo &ci, CfgState &st) {
      int id = Intern({.kind = ObjKey::Kind::kListLoad,
                       .field = SourceText(*ci.src_ptr, ctx_)},
                      RecordKey(ci.outer));
      st.objs.try_emplace(id, ObjState{.end = EndVal::kArmedOrUnknown});
      return id;
    }

    int ResolveStmtExpr(const StmtExpr *absl_nonnull se, CfgState &st) {
      if (std::optional<ContainerOfInfo> ci = CanonicalContainerOf(se, ctx_)) {
        return ResolveListLoad(*ci, st);
      }
      if (std::optional<ContainerOfInfo> li =
              IsListFirstEntryOrNull(se, ctx_)) {
        return ResolveListLoad(*li, st);
      }
      if (std::optional<bool> z =
              AllocStmtExprZeroed(se, parent_.prog_, parent_.types_, ctx_)) {
        int id = Intern({.kind = ObjKey::Kind::kAlloc, .ptr = se},
                        RecordKeyOfType(se->getType()));
        st.objs[id] = {.end = *z ? EndVal::kClean : EndVal::kArmedOrUnknown,
                       .unique_fresh = *z};
        return id;
      }
      return -1;
    }

    int ResolveCallExpr(const CallExpr *absl_nonnull call, QualType expr_type,
                        CfgState &st) {
      const FunctionDecl *callee = call->getDirectCallee();
      if (callee == nullptr) {
        return -1;
      }
      if (std::optional<bool> z =
              AllocCallZeroed(call, callee, parent_.prog_, ctx_)) {
        int id = Intern({.kind = ObjKey::Kind::kAlloc, .ptr = call},
                        RecordKeyOfType(expr_type));
        st.objs[id] = {.end = *z ? EndVal::kClean : EndVal::kArmedOrUnknown,
                       .unique_fresh = *z};
        return id;
      }
      if (const FuseFunction *cf = parent_.prog_.Ours(callee);
          cf != nullptr &&
          parent_.summaries_.at(cf).returns_fresh_clean_unique) {
        int id = Intern({.kind = ObjKey::Kind::kAlloc, .ptr = call},
                        RecordKeyOfType(call->getType()));
        st.objs[id] = {.end = EndVal::kClean, .unique_fresh = true};
        return id;
      }
      return -1;
    }

    int ResolveLeaf(const Expr *absl_nonnull e, CfgState &st) {
      const Expr *u = e->IgnoreParenCasts();
      if (IsNullExpr(e, ctx_)) {
        return -2;
      }
      if (const VarDecl *v = NamedVariable(u)) {
        if (auto it = st.var_obj.find(v); it != st.var_obj.end()) {
          return it->second;
        }
        int id = Intern({.kind = ObjKey::Kind::kVar, .ptr = v},
                        RecordKeyOfType(v->getType()));
        st.objs.try_emplace(id);
        return id;
      }
      if (const auto *se = llvm::dyn_cast<StmtExpr>(u)) {
        return ResolveStmtExpr(se, st);
      }
      if (const auto *call = llvm::dyn_cast<CallExpr>(u)) {
        return ResolveCallExpr(call, e->getType(), st);
      }
      return -1;
    }

    int ResolveOwnerPtrField(const MemberExpr *absl_nonnull m,
                             const std::string &fname, int base_id,
                             CfgState &st) {
      std::string rk = RecordKeyOfType(m->getType());
      int id = Intern({.kind = ObjKey::Kind::kOwnerField,
                       .parent_id = base_id,
                       .field = fname},
                      rk, fname);
      if (st.objs.contains(id)) {
        return id;
      }
      bool clean_owner = parent_.clean_until_last_ref_.contains(fname);
      if (!clean_owner && base_id >= 0) {
        bool from_owner_param =
            Meta(base_id).param_index >= 0 && !f_.decl->isExternallyVisible() &&
            !parent_.counted_fields_.contains(
                absl::StrCat(RecordOfField(fname), ".count"));
        clean_owner = Meta(base_id).is_stack_owner || IsCtxSlot(base_id) ||
                      from_owner_param;
      }
      st.objs[id] = {.end = (!IsArmedType(rk) && clean_owner)
                                ? EndVal::kClean
                                : EndVal::kArmedOrUnknown};
      return id;
    }

    int ResolveMember(const MemberExpr *absl_nonnull m, QualType expr_type,
                      int base_id, CfgState &st) {
      std::string fname = NameOfField(FieldOf(m));
      if (IsOpaqueSlotName(fname)) {
        int id = Intern({.kind = ObjKey::Kind::kOpaqueSlot,
                         .parent_id = base_id,
                         .field = fname},
                        RecordKeyOfType(expr_type));
        st.objs.try_emplace(id, ObjState{.end = EndVal::kArmedOrUnknown});
        return id;
      }
      if (!m->getType()->isPointerType()) {
        // Embedded by-value T_args_owner is refused in Layer 0.
        return base_id;
      }
      if (parent_.types_.IsNonCbTracked(m->getType())) {
        return ResolveOwnerPtrField(m, fname, base_id, st);
      }
      return -1;
    }

    const Expr *absl_nullable PeelResolveExpr(const Expr *absl_nonnull e,
                                              std::vector<MemberFrame> &members,
                                              bool &unknown) const {
      const Expr *u = e->IgnoreParenCasts();
      if (const Expr *ad = AddressedBy(u)) {
        return ad;
      }
      if (const auto *cond = llvm::dyn_cast<ConditionalOperator>(u)) {
        if (!IsNullExpr(cond->getFalseExpr(), ctx_)) {
          unknown = true;
          return nullptr;
        }
        return cond->getTrueExpr();
      }
      if (const auto *se = llvm::dyn_cast<StmtExpr>(u)) {
        if (std::optional<ContainerOfInfo> ci = CanonicalContainerOf(se, ctx_);
            ci.has_value() && !IsListOrRbNodePtr(ci->src_ptr->getType())) {
          return ci->src_ptr;
        }
      }
      if (const MemberExpr *m = MemberOf(u)) {
        members.emplace_back(m, e->getType());
        return m->getBase();
      }
      return nullptr;
    }

    int Resolve(const Expr *absl_nonnull e, CfgState &st) {
      std::vector<MemberFrame> members;
      bool unknown = false;
      while (const Expr *next = PeelResolveExpr(e, members, unknown)) {
        e = next;
      }
      if (unknown) {
        return -1;
      }
      int id = ResolveLeaf(e, st);
      while (!members.empty()) {
        MemberFrame mf = members.back();
        members.pop_back();
        id = ResolveMember(mf.m, mf.expr_type, id, st);
      }
      return id;
    }

    void CheckUseAfterSend(int id, const Stmt *absl_nonnull s,
                           bool is_send_or_arm, std::string_view what,
                           const CfgState &st) {
      auto it = st.objs.find(id);
      if (it == st.objs.end()) {
        return;
      }
      SentVal sv = it->second.sent;
      if (collect_violations_ &&
          (sv == SentVal::kSentAsync ||
           (is_send_or_arm && sv == SentVal::kMaybeSentAsync))) {
        res_.violations.push_back(
            absl::StrCat(what, " after async send", LocationText(s, ctx_)));
      }
    }

    void MarkArmed(int id, CfgState &st) {
      if (id < 0) {
        return;
      }
      ObjState &os = st.objs[id];
      os.end = EndVal::kArmedOrUnknown;
      os.unique_fresh = false;
      os.armed_in_fn = true;
      os.armed_unfreed = true;
      if (int pidx = Meta(id).param_index; pidx >= 0) {
        res_.summary.params[static_cast<size_t>(pidx)].arms = true;
      }
      const std::string &of = Meta(id).owner_field;
      int owner_id = Meta(id).key.parent_id;
      if (!of.empty() && parent_.clean_until_last_ref_.contains(of)) {
        auto oit = st.objs.find(owner_id);
        if (oit == st.objs.end() || !oit->second.last_ref_gated) {
          res_.disqualified_fields.insert(of);
        }
      }
      if (Meta(id).key.kind != ObjKey::Kind::kOwnerField) {
        return;
      }
      if (owner_id >= 0 && Meta(owner_id).param_index >= 0) {
        size_t op = static_cast<size_t>(Meta(owner_id).param_index);
        res_.summary.params[op].arms = true;
        param_owner_modified_[op] = true;
      }
      if (IsCtxSlot(owner_id)) {
        saw_ctx_owner_modified_ = true;
      }
    }

    void MarkFreed(int id, CfgState &st) {
      for (auto &[oid, os] : st.objs) {
        if (IsOwnerChild(oid, id)) {
          os.armed_unfreed = false;
        }
      }
      if (Meta(id).param_index >= 0) {
        res_.summary.params[static_cast<size_t>(Meta(id).param_index)].frees =
            true;
      }
    }

    void StepIomapCtxInit(const VarDecl *absl_nonnull vd,
                          const RecordDecl *absl_nonnull ir, CfgState &st) {
      if (!vd->hasInit()) {
        return;
      }
      const auto *init =
          llvm::dyn_cast<InitListExpr>(vd->getInit()->IgnoreParenImpCasts());
      if (init == nullptr) {
        return;
      }
      std::string rname = ir->getNameAsString();
      for (const auto &[fn, fe] : FieldsOf(init)) {
        if (fn == "ops") {
          const Expr *ad = AddressedBy(fe->IgnoreParenCasts());
          const VarDecl *tv = ad == nullptr ? nullptr : NamedVariable(ad);
          if (tv != nullptr) {
            st.ctx_ops[vd] = tv->getCanonicalDecl();
          }
        } else if (IsIomapCtxSlot(absl::StrCat(rname, ".", fn))) {
          if (int oid = Resolve(fe, st); oid >= 0) {
            st.ctx_owner[vd] = oid;
          }
        }
      }
    }

    void StepDeclVar(const VarDecl *absl_nonnull vd, CfgState &st) {
      if (IsArgsOrHolderVal(parent_.types_, vd->getType())) {
        int id = Intern({.kind = ObjKey::Kind::kVar, .ptr = vd},
                        RecordKeyOfType(vd->getType()));
        st.var_obj[vd] = id;
        bool zeroed =
            vd->hasInit() &&
            llvm::isa<InitListExpr>(vd->getInit()->IgnoreParenImpCasts());
        st.objs[id] = {.end = zeroed ? EndVal::kClean : EndVal::kArmedOrUnknown,
                       .unique_fresh = zeroed};
        return;
      }
      if (IsArgsOwnerVal(parent_.types_, vd->getType())) {
        // Layer 0 refuses any non-null T_args_ptr initializer.
        int id = Intern({.kind = ObjKey::Kind::kVar, .ptr = vd},
                        RecordKeyOfType(vd->getType()), "",
                        /*stack_owner=*/true);
        st.var_obj[vd] = id;
        st.objs[id] = {.end = EndVal::kClean, .unique_fresh = true};
        return;
      }
      if (vd->getType()->isPointerType() &&
          parent_.types_.HasAnyBit(vd->getType(), kArgsBit)) {
        if (!vd->hasInit()) {
          st.var_obj[vd] = -1;
        } else if (int rhs_id = Resolve(vd->getInit(), st); rhs_id != -2) {
          st.var_obj[vd] = rhs_id;
        }
        return;
      }
      if (const RecordDecl *ir = RecordOf(vd->getType());
          ir != nullptr && IsIomapCtxRecord(ir->getName())) {
        StepIomapCtxInit(vd, ir, st);
        return;
      }
      if (vd->hasInit() && vd->getType()->isIntegralOrEnumerationType() &&
          st.last_async_expr != nullptr &&
          vd->getInit()->IgnoreParenCasts() ==
              st.last_async_expr->IgnoreParenCasts()) {
        st.async_err_var[vd] = st.last_async_obj;
      }
    }

    void DropDeadLocalAlias(int old_id, int rhs_id, CfgState &st) {
      if (old_id < 0 || old_id == rhs_id || Meta(old_id).param_index >= 0) {
        return;
      }
      ObjKey::Kind k = Meta(old_id).key.kind;
      if (k != ObjKey::Kind::kVar && k != ObjKey::Kind::kAlloc) {
        return;
      }
      if (absl::c_none_of(st.var_obj, [&](const auto &kv) {
            return kv.second == old_id;
          })) {
        st.objs.erase(old_id);
      }
    }

    void StepLocalVarAssign(const VarDecl *absl_nonnull lhs_v,
                            const Expr *absl_nonnull rhs, CfgState &st) {
      if (parent_.types_.IsNonCbTracked(lhs_v->getType())) {
        int old_id = st.var_obj.contains(lhs_v) ? st.var_obj.at(lhs_v) : -1;
        int rhs_id = Resolve(rhs, st);
        if (rhs_id == -2) {
          st.var_obj.erase(lhs_v);
        } else {
          st.var_obj[lhs_v] = rhs_id;
        }
        DropDeadLocalAlias(old_id, rhs_id, st);
      } else if (lhs_v->getType()->isIntegralOrEnumerationType()) {
        st.async_err_var.erase(lhs_v);
        if (st.last_async_expr != nullptr &&
            rhs->IgnoreParenCasts() == st.last_async_expr->IgnoreParenCasts()) {
          st.async_err_var[lhs_v] = st.last_async_obj;
        }
      }
    }

    void TrackOwnerStoreRhs(int rhs_id, bool counted_clean, CfgState &st) {
      for (const std::string &scf : st.objs[rhs_id].stored_clean_fields) {
        res_.disqualified_fields.insert(scf);
      }
      if (!Meta(rhs_id).owner_field.empty() &&
          parent_.clean_until_last_ref_.contains(Meta(rhs_id).owner_field)) {
        res_.disqualified_fields.insert(Meta(rhs_id).owner_field);
      }
      st.objs[rhs_id].unique_fresh = false;
      if (st.objs[rhs_id].end == EndVal::kArmedOrUnknown) {
        RecordArmedType(rhs_id);
      } else if (!counted_clean) {
        // Aliasing rhs into a non-counted owner marks the local alias unknown
        // so it cannot be sync-sent.
        st.objs[rhs_id].end = EndVal::kArmedOrUnknown;
      }
    }

    void StepOwnerFieldAssign(const MemberExpr *absl_nonnull m,
                              const std::string &lhs_f,
                              const Expr *absl_nonnull rhs, CfgState &st) {
      int base_id = Resolve(m->getBase(), st);
      if (base_id >= 0 && Meta(base_id).param_index >= 0) {
        param_owner_modified_[static_cast<size_t>(Meta(base_id).param_index)] =
            true;
      }
      if (IsCtxSlot(base_id)) {
        saw_ctx_owner_modified_ = true;
      }
      int fid = Intern({.kind = ObjKey::Kind::kOwnerField,
                        .parent_id = base_id,
                        .field = lhs_f},
                       RecordKeyOfType(m->getType()), lhs_f);
      if (IsNullExpr(rhs, ctx_)) {
        st.objs[fid] = {.end = EndVal::kClean, .sent = SentVal::kNotSent};
        return;
      }
      int rhs_id = Resolve(rhs, st);
      bool rhs_fresh_unique = rhs_id >= 0 &&
                              st.objs[rhs_id].end == EndVal::kClean &&
                              st.objs[rhs_id].unique_fresh;
      bool counted_clean = parent_.clean_until_last_ref_.contains(lhs_f);
      if (rhs_id >= 0) {
        TrackOwnerStoreRhs(rhs_id, counted_clean, st);
      }
      if (counted_clean) {
        if (!rhs_fresh_unique) {
          res_.disqualified_fields.insert(lhs_f);
        } else {
          st.objs[rhs_id].stored_clean_fields.insert(lhs_f);
        }
      }
      st.objs[fid] = {
          .end = rhs_fresh_unique ? EndVal::kClean : EndVal::kArmedOrUnknown,
          .sent = SentVal::kNotSent};
    }

    void StepAssign(const BinaryOperator *absl_nonnull bin, CfgState &st) {
      const Expr *lhs_e = bin->getLHS()->IgnoreParenCasts();
      std::string lhs_f = NameOfLvalue(lhs_e);
      if (lhs_f == kArgsEnd) {
        const MemberExpr *m = MemberOf(lhs_e);
        int id = Resolve(m->getBase(), st);
        CheckUseAfterSend(id, bin, /*is_send_or_arm=*/true,
                          "sets end on object", st);
        // Storing NULL to args->end is refused in Layer 0.
        MarkArmed(id, st);
        return;
      }
      if (const MemberExpr *m = MemberOf(lhs_e);
          m != nullptr &&
          parent_.types_.HasValBit(m->getBase()->getType(), kArgsBit)) {
        CheckUseAfterSend(Resolve(m->getBase(), st), bin,
                          /*is_send_or_arm=*/false, "modifies object", st);
      }
      if (const VarDecl *lhs_v = NamedVariable(lhs_e)) {
        StepLocalVarAssign(lhs_v, bin->getRHS(), st);
        return;
      }
      if (const MemberExpr *m = MemberOf(lhs_e);
          m != nullptr && IsArgsOrHolderPtr(parent_.types_, m->getType())) {
        StepOwnerFieldAssign(m, lhs_f, bin->getRHS(), st);
      }
    }

    void StepListPublish(const CallExpr *absl_nonnull call, CfgState &st) {
      const Expr *ad = AddressedBy(call->getArg(0)->IgnoreParenCasts());
      const MemberExpr *m = ad == nullptr ? nullptr : MemberOf(ad);
      if (m == nullptr) {
        return;
      }
      if (int id = Resolve(m->getBase(), st); id >= 0) {
        st.objs[id].unique_fresh = false;
        if (st.objs[id].end == EndVal::kArmedOrUnknown) {
          RecordArmedType(id);
        }
      }
    }

    bool StepListCall(const CallExpr *absl_nonnull call, std::string_view name,
                      CfgState &st) {
      constexpr std::array<std::string_view, 4> kListPub = {
          "list_add", "list_move", "rb_link_node", "rb_insert_color"};
      if (absl::c_any_of(kListPub, [&](std::string_view p) {
            return name.starts_with(p);
          })) {
        StepListPublish(call, st);
        return true;
      }
      if (name.starts_with("list_del") || name.starts_with("rb_erase")) {
        for (auto &[oid, os] : st.objs) {
          if (Meta(oid).key.kind == ObjKey::Kind::kListLoad) {
            os.sent = SentVal::kNotSent;
          }
        }
        return true;
      }
      return false;
    }

    void StepSafeFunnelCall(const CallExpr *absl_nonnull call, CfgState &st) {
      for (unsigned i = 0; i < call->getNumArgs(); ++i) {
        if (!IsFuseArgsPtr(call->getArg(i)->getType())) {
          continue;
        }
        int id = Resolve(call->getArg(i), st);
        CheckUseAfterSend(id, call, /*is_send_or_arm=*/true,
                          "re-sends object asynchronously", st);
        if (id < 0) {
          continue;
        }
        st.objs[id].sent = SentVal::kSentAsync;
        st.objs[id].unique_fresh = false;
        st.last_async_expr = call;
        st.last_async_obj = id;
        if (Meta(id).param_index >= 0) {
          res_.summary.params[static_cast<size_t>(Meta(id).param_index)]
              .sends_async = true;
        }
        if (Meta(id).key.kind == ObjKey::Kind::kOwnerField &&
            IsCtxSlot(Meta(id).key.parent_id)) {
          saw_ctx_owner_modified_ = true;
        }
      }
    }

    void StepUnsafeFunnelCall(const CallExpr *absl_nonnull call,
                              const FuseFunction *absl_nonnull cf,
                              CfgState &st) {
      for (unsigned i = 0; i < call->getNumArgs(); ++i) {
        if (!IsFuseArgsPtr(call->getArg(i)->getType())) {
          continue;
        }
        int id = Resolve(call->getArg(i), st);
        CheckUseAfterSend(id, call, /*is_send_or_arm=*/true,
                          "sends object synchronously", st);
        auto oit = st.objs.find(id);
        if (collect_violations_ &&
            (oit == st.objs.end() || oit->second.end != EndVal::kClean)) {
          res_.violations.push_back(
              absl::StrCat("may pass armed or unknown end to ", cf->where,
                           LocationText(call, ctx_)));
        }
        if (id >= 0 && Meta(id).param_index >= 0) {
          auto &ps =
              res_.summary.params[static_cast<size_t>(Meta(id).param_index)];
          ps.needs_clean = true;
          ps.sends_sync = true;
        }
      }
    }

    void FindExtCallerContext(const CallExpr *absl_nonnull call,
                              const CfgState &st,
                              const VarDecl *absl_nullable &table_var,
                              int &ctx_owner_id) const {
      for (const Expr *arg : call->arguments()) {
        const Expr *ad = AddressedBy(arg->IgnoreParenCasts());
        const VarDecl *v = ad == nullptr ? nullptr : NamedVariable(ad);
        if (v == nullptr) {
          continue;
        }
        if (auto it = st.ctx_ops.find(v); it != st.ctx_ops.end()) {
          table_var = it->second;
        }
        if (auto it = st.ctx_owner.find(v); it != st.ctx_owner.end()) {
          ctx_owner_id = it->second;
        }
        if (parent_.cb_table_vars_.contains(v->getCanonicalDecl())) {
          table_var = v->getCanonicalDecl();
        }
      }
    }

    void StepExtCallerCall(const CallExpr *absl_nonnull call,
                           std::string_view name, CfgState &st) {
      const VarDecl *table_var = nullptr;
      int ctx_owner_id = -1;
      FindExtCallerContext(call, st, table_var, ctx_owner_id);
      if (table_var == nullptr || ctx_owner_id < 0) {
        return;
      }
      absl::btree_map<std::string, OwnerEffect> effs =
          parent_.TableSlotEffects(table_var);
      if (absl::c_none_of(effs, [](const auto &kv) {
            return kv.second != OwnerEffect::kReadOnly;
          })) {
        return;
      }
      ExtCallerResult er = VerifyExternalCaller(
          parent_.caller_defs_.at(std::string(name)), effs,
          parent_.caller_defs_);
      if (!er.ok && collect_violations_) {
        res_.violations.push_back(
            absl::StrCat(er.why, LocationText(call, ctx_)));
      }
      if (!er.consumed) {
        return;
      }
      for (size_t idx = 0; idx < pool_.size(); ++idx) {
        int oid = static_cast<int>(idx);
        if (IsOwnerChild(oid, ctx_owner_id)) {
          st.objs[oid].end = EndVal::kArmedOrUnknown;
          st.objs[oid].sent = SentVal::kSentAsync;
        }
      }
    }

    void CheckAliasedPair(const CallExpr *absl_nonnull call,
                          const FuseFunction *absl_nonnull cf,
                          const ArgsSummary &csum,
                          const std::vector<int> &arg_ids, unsigned i,
                          unsigned j) {
      if (!parent_.types_.IsNonCbTracked(call->getArg(j)->getType()) ||
          (csum.params[i].ReadOnly() && csum.params[j].ReadOnly())) {
        return;
      }
      int ai = arg_ids[i];
      int aj = arg_ids[j];
      Bucket bi = TrackedBucket(parent_.types_, call->getArg(i)->getType());
      bool same = ai >= 0 && ai == aj;
      bool linked = IsOwnerChild(ai, aj) || IsOwnerChild(aj, ai);
      bool compat_unknown =
          (ai == -1 || aj == -1) &&
          bi == TrackedBucket(parent_.types_, call->getArg(j)->getType());
      if (same || linked || compat_unknown) {
        res_.violations.push_back(absl::StrCat(
            "may pass the same tracked object as two arguments to ", cf->where,
            LocationText(call, ctx_)));
      }
    }

    void CheckAliasedArgs(const CallExpr *absl_nonnull call,
                          const FuseFunction *absl_nonnull cf,
                          const ArgsSummary &csum,
                          const std::vector<int> &arg_ids) {
      if (!collect_violations_) {
        return;
      }
      unsigned nargs = static_cast<unsigned>(arg_ids.size());
      for (unsigned i = 0; i < nargs; ++i) {
        if (!parent_.types_.IsNonCbTracked(call->getArg(i)->getType())) {
          continue;
        }
        for (unsigned j = i + 1; j < nargs; ++j) {
          CheckAliasedPair(call, cf, csum, arg_ids, i, j);
        }
      }
    }

    void PropagateSent(int id, SentVal sv, bool is_definite, CfgState &st) {
      if (id < 0) {
        return;
      }
      st.objs[id].sent = std::max(st.objs[id].sent, sv);
      st.objs[id].unique_fresh = false;
      if (Meta(id).param_index >= 0) {
        auto &ps =
            res_.summary.params[static_cast<size_t>(Meta(id).param_index)];
        (is_definite ? ps.sends_async : ps.may_send_async) = true;
      }
      if (Meta(id).key.kind == ObjKey::Kind::kOwnerField) {
        int oid = Meta(id).key.parent_id;
        if (oid >= 0 && Meta(oid).param_index >= 0) {
          param_owner_modified_[static_cast<size_t>(Meta(oid).param_index)] =
              true;
        }
      }
    }

    void ApplyCalleeOwnerEffect(int id, OwnerEffect oe,
                                const absl::btree_set<std::string> &dirty_fs,
                                CfgState &st) {
      if (oe == OwnerEffect::kReadOnly || id < 0) {
        return;
      }
      if (Meta(id).param_index >= 0) {
        param_owner_modified_[static_cast<size_t>(Meta(id).param_index)] = true;
      }
      if (IsCtxSlot(id)) {
        saw_ctx_owner_modified_ = true;
      }
      if (oe != OwnerEffect::kConsumesOnce) {
        return;
      }
      for (auto &[oid, os] : st.objs) {
        if (IsOwnerChild(oid, id) && dirty_fs.contains(Meta(oid).owner_field)) {
          os.end = EndVal::kArmedOrUnknown;
          os.sent = SentVal::kSentAsync;
        }
      }
      if (IsCtxSlot(id)) {
        saw_ctx_owner_dirty_exit_ = true;
      }
    }

    void CheckCalleeArgPreCall(const CallExpr *absl_nonnull call,
                               const FuseFunction *absl_nonnull cf,
                               const ParamSummary &ps, int id,
                               const CfgState &st) {
      if (ps.needs_clean) {
        CheckUseAfterSend(id, call, /*is_send_or_arm=*/true,
                          "passes sent object to sync helper", st);
        auto oit = st.objs.find(id);
        if (collect_violations_ &&
            (oit == st.objs.end() || oit->second.end != EndVal::kClean)) {
          res_.violations.push_back(
              absl::StrCat("may pass armed or unknown end to ", cf->where,
                           LocationText(call, ctx_)));
        }
      }
      if (ps.arms) {
        CheckUseAfterSend(id, call, /*is_send_or_arm=*/true, "arms object", st);
      }
      if (ps.sends_async || ps.may_send_async) {
        CheckUseAfterSend(id, call, /*is_send_or_arm=*/true, "re-sends object",
                          st);
      }
      if (ps.frees) {
        CheckUseAfterSend(id, call, /*is_send_or_arm=*/false, "frees object",
                          st);
      }
    }

    void ApplyCalleeArgSummary(const CallExpr *absl_nonnull call,
                               const FuseFunction *absl_nonnull cf,
                               const ParamSummary &ps, int id, CfgState &st) {
      CheckCalleeArgPreCall(call, cf, ps, id, st);
      if (ps.needs_clean && id >= 0 && Meta(id).param_index >= 0) {
        res_.summary.params[static_cast<size_t>(Meta(id).param_index)]
            .needs_clean = true;
      }
      if (ps.arms) {
        MarkArmed(id, st);
      }
      if (ps.sends_async || ps.may_send_async) {
        PropagateSent(id,
                      ps.sends_async ? SentVal::kSentAsync
                                     : SentVal::kMaybeSentAsync,
                      ps.sends_async, st);
      }
      if (ps.sends_sync && id >= 0 && Meta(id).param_index >= 0) {
        res_.summary.params[static_cast<size_t>(Meta(id).param_index)]
            .sends_sync = true;
      }
      if (ps.frees && id >= 0) {
        MarkFreed(id, st);
      }
      ApplyCalleeOwnerEffect(id, ps.owner_effect, ps.owner_dirty_fields, st);
    }

    void StepFuseCall(const CallExpr *absl_nonnull call,
                      const FuseFunction *absl_nonnull cf, CfgState &st) {
      const ArgsSummary &csum = parent_.summaries_.at(cf);
      unsigned nargs = std::min<unsigned>(
          call->getNumArgs(), static_cast<unsigned>(csum.params.size()));
      std::vector<int> arg_ids(nargs, -1);
      for (unsigned i = 0; i < nargs; ++i) {
        if (parent_.types_.IsNonCbTracked(call->getArg(i)->getType())) {
          arg_ids[i] = Resolve(call->getArg(i), st);
        }
      }
      CheckAliasedArgs(call, cf, csum, arg_ids);
      for (unsigned i = 0; i < nargs; ++i) {
        if (parent_.types_.IsNonCbTracked(call->getArg(i)->getType())) {
          ApplyCalleeArgSummary(call, cf, csum.params[i], arg_ids[i], st);
        }
      }
    }

    bool StepSpecialCall(const CallExpr *absl_nonnull call,
                         std::string_view name, CfgState &st) {
      if (name == "refcount_dec_and_test") {
        const Expr *ad = AddressedBy(call->getArg(0)->IgnoreParenCasts());
        const MemberExpr *m = ad == nullptr ? nullptr : MemberOf(ad);
        if (m != nullptr &&
            parent_.counted_fields_.contains(NameOfField(FieldOf(m)))) {
          if (int owner_id = Resolve(m->getBase(), st); owner_id >= 0) {
            st.last_ref_expr = call;
            st.last_ref_owner = owner_id;
          }
        }
        return true;
      }
      if (name == "kfree") {
        if (int id = Resolve(call->getArg(0), st); id >= 0) {
          CheckUseAfterSend(id, call, /*is_send_or_arm=*/false, "frees object",
                            st);
          MarkFreed(id, st);
        }
        return true;
      }
      if (IsMemsetName(name)) {
        if (int id = Resolve(call->getArg(0), st); id >= 0) {
          CheckUseAfterSend(id, call, /*is_send_or_arm=*/false,
                            "memsets object", st);
          st.objs[id].end = EndVal::kClean;
        }
        return true;
      }
      return false;
    }

    void StepCall(const CallExpr *absl_nonnull call, CfgState &st) {
      const FunctionDecl *callee = call->getDirectCallee();
      if (callee == nullptr) {
        return;
      }
      std::string_view name = NameOf(callee);
      if (StepSpecialCall(call, name, st) || StepListCall(call, name, st)) {
        return;
      }
      if (const FuseFunction *cf = parent_.prog_.Ours(callee)) {
        if (parent_.safe_funnels_.contains(cf)) {
          StepSafeFunnelCall(call, st);
        } else if (parent_.unsafe_funnels_.contains(cf)) {
          StepUnsafeFunnelCall(call, cf, st);
        } else {
          StepFuseCall(call, cf, st);
        }
      } else if (parent_.caller_defs_.contains(std::string(name))) {
        StepExtCallerCall(call, name, st);
      }
    }

    void StepReturn(const ReturnStmt *absl_nonnull ret, CfgState &st) {
      if (ret->getRetValue() == nullptr ||
          !IsArgsOrHolderPtr(parent_.types_, f_.decl->getReturnType()) ||
          IsNullExpr(ret->getRetValue(), ctx_)) {
        return;
      }
      int rid = Resolve(ret->getRetValue(), st);
      if (rid < 0) {
        return_always_clean_unique_ = false;
        return;
      }
      if (!Meta(rid).owner_field.empty() &&
          parent_.clean_until_last_ref_.contains(Meta(rid).owner_field)) {
        res_.disqualified_fields.insert(Meta(rid).owner_field);
      }
      for (const std::string &scf : st.objs[rid].stored_clean_fields) {
        res_.disqualified_fields.insert(scf);
      }
      if (st.objs[rid].end == EndVal::kClean && st.objs[rid].unique_fresh) {
        saw_clean_unique_return_ = true;
        return;
      }
      return_always_clean_unique_ = false;
      if (st.objs[rid].end == EndVal::kArmedOrUnknown) {
        RecordArmedType(rid);
        if (collect_violations_ && f_.decl->isExternallyVisible()) {
          res_.violations.push_back(absl::StrCat(
              "externally visible function returns armed fuse_args",
              LocationText(ret, ctx_)));
        }
      }
    }

    void StepStmt(const Stmt *absl_nonnull s, CfgState &st) {
      if (const auto *ds = llvm::dyn_cast<DeclStmt>(s)) {
        for (const VarDecl *vd : VarDeclsOf(ds)) {
          StepDeclVar(vd, st);
        }
      } else if (const auto *bin = llvm::dyn_cast<BinaryOperator>(s);
                 bin != nullptr && bin->getOpcode() == clang::BO_Assign) {
        StepAssign(bin, st);
      } else if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
        StepCall(call, st);
      } else if (const auto *ret = llvm::dyn_cast<ReturnStmt>(s)) {
        StepReturn(ret, st);
      }
    }

    void CheckExitOwnerField(int id, const ObjState &os) {
      int oid = Meta(id).key.parent_id;
      if (IsCtxSlot(oid)) {
        saw_ctx_owner_read_ = true;
        if (os.armed_in_fn || os.sent != SentVal::kNotSent ||
            (os.end != EndVal::kClean && !IsArmedType(Meta(id).record))) {
          saw_ctx_owner_dirty_exit_ = true;
        }
      }
      if (oid >= 0 && Meta(oid).param_index >= 0 &&
          (os.armed_in_fn || os.sent != SentVal::kNotSent)) {
        size_t op = static_cast<size_t>(Meta(oid).param_index);
        param_owner_dirty_exit_[op] = true;
        res_.summary.params[op].owner_dirty_fields.insert(Meta(id).owner_field);
      }
    }

    void CheckExitBlock(const CfgState &st) {
      for (const auto &[id, os] : st.objs) {
        const std::string &of = Meta(id).owner_field;
        if (!of.empty() && parent_.clean_until_last_ref_.contains(of) &&
            os.armed_unfreed) {
          res_.disqualified_fields.insert(of);
        }
        if (Meta(id).key.kind == ObjKey::Kind::kOwnerField) {
          CheckExitOwnerField(id, os);
        }
      }
    }

    BranchHints AnalyzeBranchCond(const CFGBlock *absl_nonnull blk,
                                  const CfgState &st) const {
      BranchHints h;
      const Expr *cond = nullptr;
      if (const auto *if_s =
              llvm::dyn_cast_or_null<clang::IfStmt>(blk->getTerminatorStmt())) {
        cond = if_s->getCond();
      } else if (const auto *co = llvm::dyn_cast_or_null<ConditionalOperator>(
                     blk->getTerminatorStmt())) {
        cond = co->getCond();
      }
      if (cond == nullptr) {
        return h;
      }
      bool negated = false;
      const Expr *u = StripExpectAndLNot(cond, negated);
      bool nonzero_cmp = false;
      if (!negated) {
        u = StripNonZeroComparison(u, ctx_, nonzero_cmp);
      }
      if (!negated && !nonzero_cmp && st.last_ref_expr != nullptr &&
          u == st.last_ref_expr->IgnoreParenCasts()) {
        h.ref_gate_true = st.last_ref_owner;
      }
      int a_obj = -1;
      if (st.last_async_expr != nullptr &&
          u == st.last_async_expr->IgnoreParenCasts()) {
        a_obj = st.last_async_obj;
      } else if (const VarDecl *av = NamedVariable(u);
                 av != nullptr && st.async_err_var.contains(av)) {
        a_obj = st.async_err_var.at(av);
      }
      if (a_obj >= 0) {
        (negated ? h.async_err_false : h.async_err_true) = a_obj;
      }
      return h;
    }

    void PropagateEdges(
        const CFGBlock *absl_nonnull blk, const CfgState &st,
        absl::FunctionRef<void(const CFGBlock *absl_nullable, const CfgState &)>
            push_edge) const {
      BranchHints h = AnalyzeBranchCond(blk, st);
      size_t idx = 0;
      for (const clang::CFGBlock::AdjacentBlock &adj : blk->succs()) {
        size_t cur_idx = idx++;
        const CFGBlock *succ = adj.getReachableBlock();
        if (succ == nullptr) {
          continue;
        }
        CfgState edge = st;
        edge.last_ref_expr = nullptr;
        edge.last_ref_owner = -1;
        edge.last_async_expr = nullptr;
        edge.last_async_obj = -1;
        if (cur_idx == 0 && h.ref_gate_true >= 0) {
          edge.objs[h.ref_gate_true].last_ref_gated = true;
        }
        if (cur_idx == 0 && h.async_err_true >= 0) {
          edge.objs[h.async_err_true].sent = SentVal::kNotSent;
        } else if (cur_idx == 1 && h.async_err_false >= 0) {
          edge.objs[h.async_err_false].sent = SentVal::kNotSent;
        }
        push_edge(succ, edge);
      }
    }

    void CheckExternallyVisibleViolations() {
      if (!collect_violations_ || !f_.decl->isExternallyVisible()) {
        return;
      }
      for (unsigned i = 0; i < nparams_; ++i) {
        if (!IsArgsOrHolderPtr(parent_.types_,
                               f_.decl->getParamDecl(i)->getType())) {
          continue;
        }
        if (res_.summary.params[i].needs_clean) {
          res_.violations.emplace_back(
              "externally visible function passes param to unsafe funnel");
        }
        if (res_.summary.params[i].arms) {
          res_.violations.emplace_back(
              "externally visible function arms end on param");
        }
      }
    }

    void FinalizeSummary() {
      for (unsigned i = 0; i < nparams_; ++i) {
        ParamSummary &ps = res_.summary.params[i];
        if (ps.sends_async && ps.sends_sync) {
          ps.sends_async = false;
          ps.may_send_async = true;
        }
        if (param_owner_modified_[i]) {
          ps.owner_effect = param_owner_dirty_exit_[i]
                                ? OwnerEffect::kConsumesOnce
                                : OwnerEffect::kPreservesClean;
        }
      }
      if (saw_ctx_owner_read_ || saw_ctx_owner_modified_) {
        OwnerEffect eff = OwnerEffect::kReadOnly;
        if (saw_ctx_owner_dirty_exit_) {
          eff = OwnerEffect::kConsumesOnce;
        } else if (saw_ctx_owner_modified_) {
          eff = OwnerEffect::kPreservesClean;
        }
        res_.summary.params[0].owner_effect = eff;
      }
      res_.summary.returns_fresh_clean_unique =
          saw_clean_unique_return_ && return_always_clean_unique_;
      CheckExternallyVisibleViolations();
    }

    const Layer3Analyzer &parent_;
    const FuseFunction &f_;
    const ASTContext &ctx_;
    bool collect_violations_ = false;
    unsigned nparams_ = 0;
    FnCfgResult res_ = {};
    absl::btree_map<ObjKey, int> key_to_id_ = {};
    std::vector<ObjMeta> pool_ = {};
    bool saw_clean_unique_return_ = false;
    bool return_always_clean_unique_ = false;
    bool saw_ctx_owner_read_ = false;
    bool saw_ctx_owner_dirty_exit_ = false;
    bool saw_ctx_owner_modified_ = false;
    std::vector<bool> param_owner_modified_ = {};
    std::vector<bool> param_owner_dirty_exit_ = {};
  };

  absl::btree_map<std::string, OwnerEffect> TableSlotEffects(
      const VarDecl *absl_nonnull table) const {
    absl::btree_map<std::string, OwnerEffect> out;
    if (!table->hasInit()) {
      return out;
    }
    const auto *init =
        llvm::cast<InitListExpr>(table->getInit()->IgnoreParenImpCasts());
    for (const auto &[slot, expr] : FieldsOf(init)) {
      const auto *ref = llvm::dyn_cast<DeclRefExpr>(expr->IgnoreParenCasts());
      const FuseFunction *ff =
          ref == nullptr
              ? nullptr
              : prog_.Ours(llvm::dyn_cast<FunctionDecl>(ref->getDecl()));
      if (ff == nullptr) {
        continue;
      }
      OwnerEffect eff = OwnerEffect::kReadOnly;
      for (const ParamSummary &ps : summaries_.at(ff).params) {
        if (static_cast<int>(ps.owner_effect) > static_cast<int>(eff)) {
          eff = ps.owner_effect;
        }
      }
      out[slot] = eff;
    }
    return out;
  }

  void InitCleanFieldsAndSummaries() {
    absl::btree_set<std::string> counted_records;
    for (const std::string &cf : counted_fields_) {
      counted_records.insert(std::string(RecordOfField(cf)));
    }
    for (const RecordDecl *def : types_.all_records()) {
      if (!counted_records.contains(def->getNameAsString())) {
        continue;
      }
      for (const FieldDecl *field : def->fields()) {
        if (IsArgsOrHolderPtr(types_, field->getType())) {
          clean_until_last_ref_.insert(NameOfField(field));
        }
      }
    }
    for (const auto &f : prog_.functions()) {
      summaries_[f.get()].params.resize(f->decl->getNumParams());
    }
  }

  void RunFixedPoint() {
    for (bool changed = true; changed;) {
      changed = false;
      for (const auto &f : prog_.functions()) {
        FuncAnalyzer fa(*this, *f, /*collect_violations=*/false);
        FnCfgResult r = fa.Run();
        if (r.summary != summaries_[f.get()]) {
          summaries_[f.get()] = std::move(r.summary);
          changed = true;
        }
        for (const std::string &df : r.disqualified_fields) {
          changed |= clean_until_last_ref_.erase(df) > 0;
        }
        for (const std::string &rk : r.new_armed_types) {
          changed |= armed_types_.insert(rk).second;
        }
      }
    }
  }

  bool IsVerifiedCtxCall(const Stmt *absl_nonnull node) const {
    const auto *call = llvm::dyn_cast<CallExpr>(node);
    const FunctionDecl *callee =
        call == nullptr ? nullptr : call->getDirectCallee();
    return callee != nullptr &&
           (caller_defs_.contains(std::string(NameOf(callee))) ||
            prog_.Ours(callee) != nullptr);
  }

  static bool InitUsesCtxTable(
      const VarDecl *absl_nonnull vd,
      const absl::flat_hash_set<const VarDecl *> &ctx_tables) {
    if (!vd->hasInit() || vd->hasGlobalStorage()) {
      return false;
    }
    const auto *init =
        llvm::dyn_cast<InitListExpr>(vd->getInit()->IgnoreParenImpCasts());
    if (init == nullptr) {
      return false;
    }
    return absl::c_any_of(FieldsOf(init), [&](const auto &kv) {
      const Expr *ad = AddressedBy(kv.second->IgnoreParenCasts());
      const VarDecl *tv = ad == nullptr ? nullptr : NamedVariable(ad);
      return tv != nullptr && ctx_tables.contains(tv->getCanonicalDecl());
    });
  }

  static absl::flat_hash_set<const VarDecl *> CollectLocalCtxVars(
      const FuseFunction &f,
      const absl::flat_hash_set<const VarDecl *> &ctx_tables) {
    absl::flat_hash_set<const VarDecl *> local_ctx_vars;
    for (const Stmt *s : f.stmts) {
      const auto *ds = llvm::dyn_cast<DeclStmt>(s);
      if (ds == nullptr) {
        continue;
      }
      for (const VarDecl *vd : VarDeclsOf(ds)) {
        if (InitUsesCtxTable(vd, ctx_tables)) {
          local_ctx_vars.insert(vd->getCanonicalDecl());
        }
      }
    }
    return local_ctx_vars;
  }

  void CheckCtxTableRef(
      const DeclRefExpr *absl_nonnull ref, const FuseFunction &f,
      const ParentMap &parent,
      std::vector<std::pair<std::string, std::string>> &refusals) const {
    const ASTContext &ctx = f.decl->getASTContext();
    const auto *addr = llvm::dyn_cast<UnaryOperator>(ParentPast(ref, parent));
    if (addr == nullptr || addr->getOpcode() != clang::UO_AddrOf) {
      refusals.emplace_back(
          f.where,
          absl::StrCat("disallowed use of context-dependent callback table",
                       LocationText(ref, ctx)));
      return;
    }
    const Stmt *ap = ParentPast(addr, parent);
    if (const auto *di = llvm::dyn_cast<clang::DesignatedInitExpr>(ap)) {
      ap = ParentPast(di, parent);
    }
    bool ok = llvm::isa<InitListExpr>(ap)
                  ? llvm::isa<DeclStmt>(ParentPast(ap, parent))
                  : IsVerifiedCtxCall(ap);
    if (!ok) {
      refusals.emplace_back(
          f.where, absl::StrCat("context-dependent callback table escapes",
                                LocationText(ref, ctx)));
    }
  }

  void CheckLocalCtxRef(
      const DeclRefExpr *absl_nonnull ref, const FuseFunction &f,
      const ParentMap &parent,
      std::vector<std::pair<std::string, std::string>> &refusals) const {
    const ASTContext &ctx = f.decl->getASTContext();
    const Stmt *p = ParentPast(ref, parent);
    if (const auto *addr = llvm::dyn_cast<UnaryOperator>(p);
        addr != nullptr && addr->getOpcode() == clang::UO_AddrOf) {
      if (!IsVerifiedCtxCall(ParentPast(addr, parent))) {
        refusals.emplace_back(
            f.where, absl::StrCat("callback-bearing context escapes or "
                                  "passed to unfollowed call",
                                  LocationText(ref, ctx)));
      }
      return;
    }
    if (const auto *m = llvm::dyn_cast<MemberExpr>(p)) {
      if (NameOfField(FieldOf(m)).ends_with(".ops")) {
        refusals.emplace_back(
            f.where, absl::StrCat("extracts callback from local context",
                                  LocationText(ref, ctx)));
      }
      return;
    }
    refusals.emplace_back(
        f.where, absl::StrCat("disallowed use of callback-bearing context",
                              LocationText(ref, ctx)));
  }

  // RunSyntaxGate already checks constness, global aliasing, returns, and
  // unfollowed external calls for cb_table_vars. Check only the context-table
  // rules specific to iomap_read_folio_ctx / iomap_writepage_ctx.
  void CheckCtxTableRefsInFn(
      const FuseFunction &f,
      const absl::flat_hash_set<const VarDecl *> &ctx_tables,
      std::vector<std::pair<std::string, std::string>> &refusals) const {
    ParentCollector pc;
    pc.TraverseStmt(const_cast<Stmt *>(f.decl->getBody()));
    absl::flat_hash_set<const VarDecl *> local_ctx_vars =
        CollectLocalCtxVars(f, ctx_tables);
    for (const Stmt *s : f.stmts) {
      const auto *ref = llvm::dyn_cast<DeclRefExpr>(s);
      const auto *rv =
          ref == nullptr ? nullptr : llvm::dyn_cast<VarDecl>(ref->getDecl());
      if (rv == nullptr) {
        continue;
      }
      const VarDecl *canon = rv->getCanonicalDecl();
      if (ctx_tables.contains(canon)) {
        CheckCtxTableRef(ref, f, pc.parent, refusals);
      } else if (local_ctx_vars.contains(canon)) {
        CheckLocalCtxRef(ref, f, pc.parent, refusals);
      }
    }
  }

  bool TableHasCtxCb(const VarDecl *absl_nonnull tv) const {
    if (!tv->hasInit()) {
      return false;
    }
    Statements st;
    st.TraverseStmt(const_cast<Expr *>(tv->getInit()));
    return absl::c_any_of(st.all, [&](const Stmt *absl_nonnull s) {
      const auto *ref = llvm::dyn_cast<DeclRefExpr>(s);
      const FuseFunction *cf =
          ref == nullptr
              ? nullptr
              : prog_.Ours(llvm::dyn_cast<FunctionDecl>(ref->getDecl()));
      return cf != nullptr &&
             absl::c_any_of(summaries_.at(cf).params,
                            [](const ParamSummary &ps) {
                              return ps.owner_effect != OwnerEffect::kReadOnly;
                            });
    });
  }

  void CheckCtxGlobalAliases(
      const absl::flat_hash_set<const VarDecl *> &ctx_tables,
      std::vector<std::pair<std::string, std::string>> &refusals) const {
    for (const VarDecl *v : prog_.variables()) {
      if (!v->hasInit() || IsDiscardedGlobal(v)) {
        continue;
      }
      Statements st;
      st.TraverseStmt(const_cast<Expr *>(v->getInit()));
      bool aliases = absl::c_any_of(st.all, [&](const Stmt *absl_nonnull s) {
        const auto *ref = llvm::dyn_cast<DeclRefExpr>(s);
        const auto *rv =
            ref == nullptr ? nullptr : llvm::dyn_cast<VarDecl>(ref->getDecl());
        return rv != nullptr && ctx_tables.contains(rv->getCanonicalDecl());
      });
      if (aliases) {
        refusals.emplace_back(
            absl::StrCat(prog_.FileOf(v), ":", v->getNameAsString()),
            "callback table aliased in another global");
      }
    }
  }

  void CheckCtxTables(
      std::vector<std::pair<std::string, std::string>> &refusals) const {
    absl::flat_hash_set<const VarDecl *> ctx_tables;
    for (const VarDecl *tv : cb_table_vars_) {
      if (TableHasCtxCb(tv)) {
        ctx_tables.insert(tv->getCanonicalDecl());
        if (tv->isExternallyVisible()) {
          refusals.emplace_back(
              absl::StrCat(prog_.FileOf(tv), ":", tv->getNameAsString()),
              "context-dependent callback table must be static const");
        }
      }
    }
    CheckCtxGlobalAliases(ctx_tables, refusals);
    for (const auto &fp : prog_.functions()) {
      bool uses = absl::c_any_of(fp->stmts, [&](const Stmt *absl_nonnull s) {
        const auto *ref = llvm::dyn_cast<DeclRefExpr>(s);
        const auto *rv =
            ref == nullptr ? nullptr : llvm::dyn_cast<VarDecl>(ref->getDecl());
        return rv != nullptr && ctx_tables.contains(rv->getCanonicalDecl());
      });
      if (uses) {
        CheckCtxTableRefsInFn(*fp, ctx_tables, refusals);
      }
    }
  }

  const FuseProgram &prog_;
  const TrackedTypes &types_;
  const absl::flat_hash_map<std::string, const FunctionDecl *> &caller_defs_;
  const absl::flat_hash_set<const VarDecl *> &cb_table_vars_;
  const absl::btree_set<std::string> &counted_fields_;
  const absl::flat_hash_set<const FuseFunction *> &safe_funnels_;
  const absl::flat_hash_set<const FuseFunction *> &unsafe_funnels_;

  absl::btree_set<std::string> clean_until_last_ref_ = {};
  absl::btree_set<std::string> armed_types_ = {};
  absl::flat_hash_map<const FuseFunction *, ArgsSummary> summaries_ = {};
};

// ---- Orchestrator & RowEmitter ----

std::vector<const FuseFunction *> PrimaryOwnersOf(
    const FuseProgram &prog,
    const absl::flat_hash_set<const FuseFunction *> &req_args_writers,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &req_sums) {
  std::vector<const FuseFunction *> owners;
  for (const auto &fp : prog.functions()) {
    const FuseFunction *f = fp.get();
    if (req_args_writers.contains(f) &&
        !req_sums.at(f).attaches_args.has_value()) {
      owners.push_back(f);
      continue;
    }
    bool calls_attacher =
        absl::c_any_of(f->stmts, [&](const Stmt *absl_nonnull s) {
          const auto *call = llvm::dyn_cast<CallExpr>(s);
          const FuseFunction *cf =
              call == nullptr ? nullptr : prog.Ours(call->getDirectCallee());
          return cf != nullptr && req_sums.at(cf).attaches_args.has_value();
        });
    if (calls_attacher) {
      owners.push_back(f);
    }
  }
  return owners;
}

std::vector<const FuseFunction *> WrapperFunnelsOf(
    const FuseProgram &prog,
    const absl::flat_hash_set<const FuseFunction *> &owners) {
  std::vector<const FuseFunction *> wrappers;
  for (const auto &fp : prog.functions()) {
    const FuseFunction *f = fp.get();
    if (owners.contains(f) || f->decl->isInlined() ||
        !IsEndSourceFile(f->where)) {
      continue;
    }
    bool forwards = absl::c_any_of(f->stmts, [&](const Stmt *absl_nonnull s) {
      const auto *call = llvm::dyn_cast<CallExpr>(s);
      const FuseFunction *cf =
          call == nullptr ? nullptr : prog.Ours(call->getDirectCallee());
      if (cf == nullptr || !owners.contains(cf)) {
        return false;
      }
      return absl::c_any_of(call->arguments(), [](const Expr *absl_nonnull a) {
        const VarDecl *v = NamedVariable(a->IgnoreParenCasts());
        return v != nullptr && llvm::isa<ParmVarDecl>(v) &&
               IsFuseArgsPtr(v->getType());
      });
    });
    if (forwards) {
      wrappers.push_back(f);
    }
  }
  return wrappers;
}

class RowEmitter {
 public:
  explicit RowEmitter(std::string_view kernel) : kernel_(kernel) {}

  void Emit(std::string row) {
    if (emitted_.insert(row).second) {
      rows_.push_back(std::move(row));
    }
  }

  void NotDerived(std::string_view where, std::string_view why) {
    Emit(absl::StrCat(kernel_, " ", where, " not derived: request `end`: ",
                      why));
  }

  void EndRow(std::string_view where, std::string_view claim) {
    Emit(absl::StrCat(kernel_, " end ", where, " | ", claim));
  }

  std::vector<std::string> TakeRows() { return std::move(rows_); }

 private:
  std::string_view kernel_;
  std::vector<std::string> rows_ = {};
  absl::btree_set<std::string> emitted_ = {};
};

void RunLayer1EndCallers(
    const FuseProgram &prog, std::optional<int64_t> finished_bit,
    const EndGateOut &l0,
    const absl::flat_hash_set<const FuseFunction *> &end_caller_set,
    RowEmitter &out) {
  if (l0.end_callers.empty()) {
    out.NotDerived("fs/fuse", "no function calls fuse_args.end");
    return;
  }
  if (!finished_bit.has_value()) {
    out.NotDerived("fs/fuse", "FR_FINISHED is not used");
    return;
  }
  auto frees_req = ComputeFreesReqSummaries(prog);
  for (const auto &[where, bit] : l0.cleared_bits) {
    if (bit == *finished_bit) {
      out.NotDerived(where, "it clears FR_FINISHED");
    }
  }
  for (const FuseFunction *f : l0.end_callers) {
    if (std::optional<std::string> err = CheckEndCallerCfg(
            *f, *finished_bit, prog, end_caller_set, frees_req)) {
      out.NotDerived(f->where, *err);
    } else {
      out.EndRow(f->where, "at most once, by atomic FR_FINISHED");
    }
  }
}

void ClassifyFunnel(
    const FuseFunction *absl_nonnull f, const FuseProgram &prog,
    const TrackedTypes &types,
    const absl::flat_hash_map<const FuseFunction *, ReqSummary> &req_sums,
    const absl::flat_hash_set<const FuseFunction *> &end_caller_set,
    absl::flat_hash_set<const FuseFunction *> &safe_funnels,
    absl::flat_hash_set<const FuseFunction *> &unsafe_funnels,
    RowEmitter &out) {
  FunnelResult r = CheckFunnelCfg(*f, prog, types, req_sums, end_caller_set,
                                  safe_funnels, unsafe_funnels);
  if (!r.ok) {
    out.NotDerived(f->where, r.why);
    return;
  }
  if (r.may_run_on_error) {
    unsafe_funnels.insert(f);
    out.EndRow(f->where, "at most once; may run when it returns an error");
  } else {
    safe_funnels.insert(f);
    out.EndRow(f->where, "at most once; never when it fails");
  }
}

void RunLayer2Funnels(
    const FuseProgram &prog, const TrackedTypes &types, const EndGateOut &l0,
    const absl::flat_hash_set<const FuseFunction *> &end_caller_set,
    absl::flat_hash_set<const FuseFunction *> &safe_funnels,
    absl::flat_hash_set<const FuseFunction *> &unsafe_funnels,
    RowEmitter &out) {
  auto req_sums = ComputeReqSummaries(prog, types, end_caller_set);
  std::vector<const FuseFunction *> owners =
      PrimaryOwnersOf(prog, l0.req_args_writers, req_sums);
  if (owners.empty()) {
    out.NotDerived("fs/fuse", "no function attaches arguments to a request");
    return;
  }
  absl::flat_hash_set<const FuseFunction *> owner_set(owners.begin(),
                                                      owners.end());
  for (const FuseFunction *f : owners) {
    ClassifyFunnel(f, prog, types, req_sums, end_caller_set, safe_funnels,
                   unsafe_funnels, out);
  }
  for (const FuseFunction *w : WrapperFunnelsOf(prog, owner_set)) {
    bool calls_failed_owner =
        absl::c_any_of(w->stmts, [&](const Stmt *absl_nonnull s) {
          const auto *call = llvm::dyn_cast<CallExpr>(s);
          const FuseFunction *cf =
              call == nullptr ? nullptr : prog.Ours(call->getDirectCallee());
          return cf != nullptr && owner_set.contains(cf) &&
                 !safe_funnels.contains(cf) && !unsafe_funnels.contains(cf);
        });
    if (calls_failed_owner) {
      out.NotDerived(w->where, "wraps an unverified send funnel");
    } else {
      ClassifyFunnel(w, prog, types, req_sums, end_caller_set, safe_funnels,
                     unsafe_funnels, out);
    }
  }
}

}  // namespace

std::vector<std::string> EndOnceRows(
    std::string_view kernel, std::span<ASTContext *const> units,
    std::string_view root, std::span<const std::string> prior_rows,
    std::span<ASTContext *const> callers) {
  FuseProgram prog(units, root);
  std::array<RootTypeSpec, 2> roots = {{
      {.name = "fuse_args", .track_pointers = true, .track_cb_tables = true},
      {.name = "fuse_req", .track_pointers = true, .track_cb_tables = true},
  }};
  TrackedTypes types = TrackedTypes::Build(units, roots);
  auto caller_defs = CollectCallerDefs(callers);
  absl::flat_hash_set<const FuseFunction *> sensitive_fns;
  absl::flat_hash_set<const VarDecl *> cb_table_vars;
  std::optional<int64_t> finished_bit;
  BuildSensitiveAndTables(prog, types, sensitive_fns, cb_table_vars,
                          finished_bit);

  RowEmitter out(kernel);
  EndGateOut l0 =
      RunEndOnceGate(prog, types, caller_defs, sensitive_fns, cb_table_vars);
  for (const auto &[where, why] : l0.refusals) {
    out.NotDerived(where, why);
  }

  absl::flat_hash_set<const FuseFunction *> end_caller_set(
      l0.end_callers.begin(), l0.end_callers.end());
  RunLayer1EndCallers(prog, finished_bit, l0, end_caller_set, out);

  absl::flat_hash_set<const FuseFunction *> safe_funnels;
  absl::flat_hash_set<const FuseFunction *> unsafe_funnels;
  RunLayer2Funnels(prog, types, l0, end_caller_set, safe_funnels,
                   unsafe_funnels, out);

  absl::btree_set<std::string> counted_fields = CountedFieldsFrom(prior_rows);
  Layer3Analyzer l3(prog, types, caller_defs, cb_table_vars, counted_fields,
                    safe_funnels, unsafe_funnels);
  for (const auto &[where, why] : l3.Run()) {
    out.NotDerived(where, why);
  }
  return out.TakeRows();
}

}  // namespace dcfs

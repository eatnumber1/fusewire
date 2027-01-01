// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/end_gate.h"

#include <array>
#include <cstddef>
#include <cstdint>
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
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/bit_ops.h"
#include "kernel/extract/outside_slots.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::BinaryOperator;
using clang::CallExpr;
using clang::DeclRefExpr;
using clang::Expr;
using clang::FieldDecl;
using clang::FunctionDecl;
using clang::InitListExpr;
using clang::MemberExpr;
using clang::QualType;
using clang::RecordDecl;
using clang::Stmt;
using clang::UnaryOperator;
using clang::VarDecl;

constexpr std::string_view kFuseArgs = "fuse_args";
constexpr std::string_view kArgsEnd = "fuse_args.end";
constexpr std::string_view kReqArgs = "fuse_req.args";
constexpr std::string_view kFlags = "fuse_req.flags";
constexpr std::string_view kFinished = "FR_FINISHED";

using ParentMap = absl::flat_hash_map<const Stmt *, const Stmt *>;

bool IsArgsOrHolderPtr(const TrackedTypes &types, QualType t) {
  return t->isPointerType() && types.HasValBit(t, kEndArgsBit);
}

bool IsArgsOwnerVal(const TrackedTypes &types, QualType t) {
  return !t->isPointerType() && !types.HasValBit(t, kEndArgsBit) &&
         types.HasAnyBit(t, kEndArgsBit);
}

bool IsEndCall(const CallExpr *absl_nonnull call) {
  const MemberExpr *m = MemberOf(call->getCallee()->IgnoreParenImpCasts());
  return m != nullptr && NameOfField(FieldOf(m)) == kArgsEnd;
}

// Whether `f` is of the kernel's own headers for bits.
bool IsOfBitHeader(const FunctionDecl &f, const FuseProgram &prog) {
  std::string file = prog.FileOf(&f);
  return file.starts_with("include/asm-generic/bitops/") ||
         (file.starts_with("arch/") &&
          file.ends_with("/include/asm/bitops.h"));
}

std::optional<BitOp> FlagOp(const CallExpr *absl_nonnull call,
                            const FuseProgram &prog) {
  const FunctionDecl *callee = call->getDirectCallee();
  if (callee == nullptr || call->getNumArgs() != 2 ||
      !IsOfBitHeader(*callee, prog)) {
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
  std::optional<int64_t> number =
      ConstantOf(call->getArg(0), callee->getASTContext());
  if (!op.has_value() || named == nullptr || !number.has_value()) {
    return std::nullopt;
  }
  op->bit = named->getDecl()->getName();
  op->number = *number;
  return op;
}

// ---- Unions ----

// The fields of each fuse_args in `rec` that begin in its first `size` bytes.
absl::btree_set<std::string> ArgsFieldsBefore(
    int64_t size, const RecordDecl *absl_nonnull rec) {
  absl::btree_set<std::string> names;
  std::vector<std::pair<const RecordDecl *, int64_t>> work = {{rec, 0}};
  while (!work.empty()) {
    auto [r, base] = work.back();
    work.pop_back();
    for (const FieldDecl *f : r->fields()) {
      int64_t at = base + OffsetOf(f);
      if (std::string_view(r->getName()) == kFuseArgs && at < size) {
        names.insert(NameOfField(f));
      }
      const RecordDecl *in =
          f->getType()->isPointerType() ? nullptr : RecordOf(f->getType());
      if (in != nullptr) {
        work.emplace_back(in->getDefinition(), at);
      }
    }
  }
  return names;
}

// Why a store in another member of the union `def` may change what is known of
// a fuse_args or a fuse_req in it; empty where none can. The fields of the
// fuse_args that it may change beside go to `overlapped`.
std::string_view WhyUnionIsUnsafe(const RecordDecl *absl_nonnull def,
                                  const TrackedTypes &types,
                                  absl::btree_set<std::string> &overlapped) {
  TrackedTypeInfo info = types.InfoOfRecord(def);
  if ((info.val_mask & ~(uint32_t{1} << kEndArgsBit)) != 0) {
    return "holds a request";
  }
  int with_args = 0;
  for (const FieldDecl *f : def->fields()) {
    if (types.HasValBit(f->getType(), kEndArgsBit)) {
      ++with_args;
      continue;
    }
    absl::btree_set<std::string> under =
        ArgsFieldsBefore(SizeOf(f->getType(), def->getASTContext()), def);
    if (types.IsNonCbTracked(f->getType()) || under.contains(kArgsEnd)) {
      return "has a member that overlaps fuse_args.end";
    }
    overlapped.merge(under);
  }
  return with_args == 1 ? "" : "has multiple fuse_args members";
}

// The unions that hold a fuse_args in which nothing overlaps its end.
absl::flat_hash_set<std::string> SafeUnions(const TrackedTypes &types,
                                            EndGate &out) {
  absl::flat_hash_set<std::string> safe;
  for (const RecordDecl *def : types.all_records()) {
    if (!def->isUnion() || types.InfoOfRecord(def).mask() == 0) {
      continue;
    }
    if (std::string_view why = WhyUnionIsUnsafe(def, types, out.overlapped);
        why.empty()) {
      safe.insert(RecordKey(def));
    } else {
      out.refusals.insert(
          {"fs/fuse", absl::StrCat("union ", def->getNameAsString(), " ", why)});
    }
  }
  return safe;
}

// ---- Statements ----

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

// Whether `flags` is only there for a function of one bit to change or ask.
bool IsOfFlagOp(const MemberExpr *absl_nonnull flags, const ParentMap &parent,
                const FuseProgram &prog) {
  for (const Stmt *up = parent.at(flags);; up = parent.at(up)) {
    if (const auto *call = llvm::dyn_cast<CallExpr>(up)) {
      const FunctionDecl *callee = call->getDirectCallee();
      return callee != nullptr && (NameOf(callee) == "__builtin_constant_p" ||
                                   (FlagOp(call, prog).has_value() &&
                                    AddressedBy(call->getArg(1)
                                                    ->IgnoreParenCasts())
                                            ->IgnoreParens() == flags));
    }
    if (const auto *asked = llvm::dyn_cast<BinaryOperator>(up)) {
      return asked->isEqualityOp();  // bitop() of linux/bitops.h
    }
    if (!llvm::isa<clang::ParenExpr, clang::CastExpr, UnaryOperator>(up)) {
      return false;
    }
  }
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

// Whether `s` is a use of `end`, of `flags` or of `args` that no path shows.
std::string CheckEndStmt(const Stmt *absl_nonnull s, const FuseFunction &f,
                         const FuseProgram &prog, const TrackedTypes &types,
                         const ParentMap &parent) {
  const ASTContext &ctx = f.decl->getASTContext();
  if (const auto *init = llvm::dyn_cast<InitListExpr>(s)) {
    return CheckEndInitList(init, types, ctx);
  }
  if (const auto *u = llvm::dyn_cast<UnaryOperator>(s);
      u != nullptr && u->getOpcode() == clang::UO_AddrOf) {
    return CheckEndAddrOf(u, types, ctx);
  }
  const auto *m = llvm::dyn_cast<MemberExpr>(s);
  if (m == nullptr) {
    return "";
  }
  std::string name = NameOfField(FieldOf(m));
  if (name == kArgsEnd && !IsAllowedEndMemberUse(m, parent)) {
    return absl::StrCat("disallowed use of fuse_args.end",
                        LocationText(m, ctx));
  }
  if (name == kFlags && !IsOfFlagOp(m, parent, prog)) {
    return absl::StrCat("direct access to fuse_req.flags",
                        LocationText(m, ctx));
  }
  if (IsArgsOwnerVal(types, m->getType())) {
    return absl::StrCat("by-value embedded args owner ", name,
                        LocationText(m, ctx));
  }
  return "";
}

// Of CollectEndUses, one call.
void CollectEndCall(const CallExpr *absl_nonnull call, const FuseFunction &f,
                    const FuseProgram &prog, EndGate &out,
                    std::vector<std::pair<std::string, int64_t>> &cleared) {
  if (IsEndCall(call)) {
    out.callers_of_end.insert(f.where);
  }
  std::optional<BitOp> op = FlagOp(call, prog);
  if (!op.has_value()) {
    return;
  }
  if (op->bit == kFinished) {
    out.finished = op->number;
  }
  if (op->to == false) {
    cleared.emplace_back(f.where, op->number);
  }
}

// What `f` does with `end`, `args` and FR_FINISHED.
// Each function that clears a bit, and the bit's number, go to `cleared`.
void CollectEndUses(const FuseFunction &f, const FuseProgram &prog,
                    EndGate &out,
                    std::vector<std::pair<std::string, int64_t>> &cleared) {
  for (const Stmt *s : f.stmts) {
    if (const auto *assign = llvm::dyn_cast<BinaryOperator>(s)) {
      out.attaches |= assign->getOpcode() == clang::BO_Assign &&
                      NameOfLvalue(assign->getLHS()) == kReqArgs;
    }
    if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
      CollectEndCall(call, f, prog, out, cleared);
    }
  }
}

SyntaxGateConfig EndGateConfig(const FuseProgram &prog,
                               const TrackedTypes &types, EndGate &out) {
  SyntaxGateConfig cfg;
  cfg.opaque_slots = {"file.private_data", "fuse_req.ring_entry"};
  cfg.slot_types_of_others = {"file.private_data fuse_dev"};
  cfg.structs_that_tell = {"fs_parameter"};
  cfg.sized_slots = {"fuse_arg.value", "fuse_in_arg.value"};
  cfg.unions_checked = SafeUnions(types, out);
  cfg.fields_checked = {std::string(kFlags)};
  cfg.bytes_used_as = {"io_uring_cmd.pdu fuse_uring_pdu"};
  cfg.sized_parameters = {{"fuse_copy_one", {.at = 1, .size = 2}},
                          {"copy_from_user", {.at = 0, .size = 2}},
                          {"copy_to_user", {.at = 1, .size = 2}}};
  cfg.macros_that_read = {"TRACE_EVENT"};
  cfg.calls_followed = {std::string(kArgsEnd)};
  cfg.errors_followed = true;
  cfg.allow_container_of_tracked = true;
  cfg.allow_cb_void_params = true;
  cfg.allow_zero_memset_roots =
      (uint32_t{1} << kEndArgsBit) | (uint32_t{1} << kEndRequestBit);
  cfg.allow_zero_memset_of_parts = true;
  cfg.allow_printk_roots = uint32_t{1} << kEndRequestBit;
  cfg.allow_typed_field_addr_ext_calls = true;
  cfg.allow_checked_stmt_expr = true;
  cfg.allowed_external_calls = {"__builtin_expect", "__builtin_constant_p"};
  for (const VarDecl *v : prog.variables()) {
    if (types.InfoOfType(v->getType()).has_cb_table) {
      cfg.cb_table_vars.insert(v->getCanonicalDecl());
    }
  }
  return cfg;
}

}  // namespace

TrackedTypes EndTypes(std::span<ASTContext *const> units) {
  std::array<RootTypeSpec, 2> roots = {{
      {.name = "fuse_args", .track_pointers = true, .track_cb_tables = true},
      {.name = "fuse_req", .track_pointers = true, .track_cb_tables = true},
  }};
  return TrackedTypes::Build(units, roots);
}

EndGate CheckEndUses(const FuseProgram &prog, const FuseProgram &outside,
                     const TrackedTypes &types) {
  EndGate out;
  absl::flat_hash_map<const FuseFunction *, ParentMap> parents;
  std::vector<std::pair<std::string, int64_t>> cleared;
  for (const auto &f : prog.functions()) {
    CollectEndUses(*f, prog, out, cleared);
    ParentCollector collector;
    collector.TraverseStmt(f->decl->getBody());
    parents[f.get()] = std::move(collector.parent);
  }
  for (const auto &[where, number] : cleared) {
    // Whatever name the bit has there.
    if (number == out.finished) {
      out.refusals.insert({where, "it clears FR_FINISHED"});
    }
  }
  SyntaxGateConfig cfg = EndGateConfig(prog, types, out);
  auto check = [&](const Stmt *absl_nonnull s, const FuseFunction &f) {
    return CheckEndStmt(s, f, prog, types, parents[&f]);
  };
  cfg.check_domain_stmt = check;
  SyntaxGateResult gate = RunGateWithOutside(prog, outside, types, cfg);
  out.error_calls = std::move(gate.error_calls);
  for (const std::string &refusal : gate.refusals) {
    size_t colon = refusal.find(": ");
    out.refusals.insert({refusal.substr(0, colon), refusal.substr(colon + 2)});
  }
  return out;
}

}  // namespace dcfs

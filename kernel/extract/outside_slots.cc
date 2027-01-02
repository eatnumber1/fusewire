// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/outside_slots.h"

#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/kernel_functions.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::BinaryOperator;
using clang::CallExpr;
using clang::CastExpr;
using clang::DeclRefExpr;
using clang::Expr;
using clang::FunctionDecl;
using clang::InitListExpr;
using clang::MemberExpr;
using clang::QualType;
using clang::Stmt;
using clang::UnaryOperator;
using clang::VarDecl;

using ParentMap = absl::flat_hash_map<const Stmt *, const Stmt *>;

class OutsideSlots {
 public:
  OutsideSlots(const FuseProgram &outside, const TrackedTypes &types,
               const absl::flat_hash_set<std::string> &filled)
      : outside_(outside), types_(types), filled_(filled) {
    for (const std::string &slot : filled) {
      carriers_.insert(slot.substr(0, slot.find('.')));
    }
    AddHolders();
    for (const clang::VarDecl *var : outside.variables()) {
      if (var->isExternallyVisible() && var->getInit() != nullptr) {
        initializers_[var->getName().str()].push_back(var->getInit());
      }
    }
  }

  absl::btree_set<std::string> Refusals(const FuseProgram &ours) {
    for (const auto &f : outside_.functions()) {
      if (f->decl->isExternallyVisible() || f->where.starts_with("include/")) {
        asked_.insert(NameOf(f->decl));
      }
    }
    for (const auto &f : ours.functions()) {
      asked_.insert(NameOf(f->decl));
    }
    for (const auto &f : ours.functions()) {
      where_ = f->where;
      ctx_ = &f->decl->getASTContext();
      for (const Stmt *s : f->stmts) {
        if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
          CheckCall(call);
        }
      }
    }
    std::vector<const FuseFunction *> reached = ReachedFrom(ours);
    FollowParameters(ours, reached);
    for (const FuseFunction *f : reached) {
      where_ = f->where;
      CheckAll(f->decl->getBody(), f->stmts, f->decl->getASTContext());
    }
    for (const VarDecl *var : outside_.variables()) {
      if (var->getInit() != nullptr) {
        where_ = absl::StrCat(outside_.FileOf(var), ":", var->getName().str());
        Statements in;
        in.TraverseStmt(var->getInit());
        CheckAll(var->getInit(), in.all, var->getASTContext());
      }
    }
    RefuseMixedUp();
    return std::move(refused_);
  }

 private:
  // Checks the statements `all` of `code`, which is of the unit `ctx`.
  void CheckAll(const Stmt *absl_nonnull code,
                const std::vector<const Stmt *> &all,
                const clang::ASTContext &ctx) {
    ctx_ = &ctx;
    ParentCollector parents;
    parents.TraverseStmt(code);
    parent_ = std::move(parents.parent);
    for (const Stmt *s : all) {
      Check(s);
    }
  }

  void Refuse(const Stmt *absl_nonnull s, std::string_view why) {
    refused_.insert(absl::StrCat(where_, ": ", why, LocationText(s, *ctx_)));
  }

  // Whether `f` is asked what it does, here or by the gate.
  bool IsAsked(const FunctionDecl &f) const {
    return outside_.Ours(&f) != nullptr || asked_.contains(NameOf(&f));
  }

  // Finds each struct that has one with a slot in it, or is in one: from the
  // address of that the slot could be reached too.
  void AddHolders() {
    absl::flat_hash_map<std::string, absl::btree_set<std::string>> fields;
    absl::flat_hash_set<const clang::ASTContext *> units;
    for (const auto &f : outside_.functions()) {
      if (const clang::ASTContext &unit = f->decl->getASTContext();
          units.insert(&unit).second) {
        AddFieldsOf(unit, fields);
      }
    }
    // In a union, a store in the member beside a slot changes it.
    absl::flat_hash_map<std::string, std::string> unions;
    for (const clang::ASTContext *unit : units) {
      AddUnionsOf(*unit, unions);
    }
    held_ = carriers_;
    for (size_t before = 0; before != carriers_.size() + held_.size();) {
      before = carriers_.size() + held_.size();
      for (const auto &[record, in] : fields) {
        if (absl::c_any_of(in, [&](const std::string &one) {
              return carriers_.contains(one);
            })) {
          carriers_.insert(record);
        }
        if (held_.contains(record)) {
          held_.insert(in.begin(), in.end());
        }
      }
    }
    RefuseUnions(unions);
  }

  void RefuseUnions(
      const absl::flat_hash_map<std::string, std::string> &unions) {
    for (const auto &[record, name] : unions) {
      if (carriers_.contains(record)) {
        refused_.insert(absl::StrCat(name, ": has a slot in a union"));
      }
    }
  }

  // Adds the unions of `unit`, each with the name of the struct it is in, or
  // its own. Finds the structs with no name that have a slot, too.
  void AddUnionsOf(const clang::ASTContext &unit,
                   absl::flat_hash_map<std::string, std::string> &unions) {
    for (const clang::Type *type : unit.getTypes()) {
      const clang::RecordDecl *record = type->getAsRecordDecl();
      if (record == nullptr || !record->isCompleteDefinition()) {
        continue;
      }
      for (const clang::FieldDecl *field : record->fields()) {
        if (IsSlot(field)) {
          carriers_.insert(RecordKey(record));
        }
        if (record->isUnion()) {
          unions[RecordKey(record)] = std::string(OwnerOf(field));
        }
      }
    }
  }

  // Adds the structs that each struct of `unit` has in it, by its name.
  static void AddFieldsOf(
      const clang::ASTContext &unit,
      absl::flat_hash_map<std::string, absl::btree_set<std::string>> &fields) {
    for (const clang::Type *type : unit.getTypes()) {
      const clang::RecordDecl *record = type->getAsRecordDecl();
      if (record == nullptr || !record->isCompleteDefinition()) {
        continue;
      }
      for (const clang::FieldDecl *field : record->fields()) {
        if (const clang::RecordDecl *in =
                UnwrapArrays(field->getType())->getAsRecordDecl()) {
          fields[RecordKey(record)].insert(RecordKey(in));
        }
      }
    }
  }

  static QualType UnwrapArrays(QualType type) {
    while (const clang::ArrayType *array = type->getAsArrayTypeUnsafe()) {
      type = array->getElementType();
    }
    return type;
  }

  // The functions of fs/iomap that `s` names, itself or in a table.
  std::vector<const FuseFunction *> NamedBy(const Stmt *absl_nonnull s) const {
    std::vector<const FuseFunction *> named;
    absl::flat_hash_set<const Expr *> seen;
    std::vector<const Stmt *> work = {s};
    while (!work.empty()) {
      const auto *ref = llvm::dyn_cast<DeclRefExpr>(work.back());
      work.pop_back();
      if (ref == nullptr) {
        continue;
      }
      if (const auto *f = llvm::dyn_cast<FunctionDecl>(ref->getDecl())) {
        if (const FuseFunction *outside = Outside(*f)) {
          named.push_back(outside);
        }
      }
      for (const Expr *init : InitializersOf(*ref->getDecl())) {
        if (seen.insert(init).second) {
          Statements in;
          in.TraverseStmt(init);
          absl::c_copy(in.all, std::back_inserter(work));
        }
      }
    }
    return named;
  }

  // The function of fs/iomap that `f`, of whatever unit, is; an inline one of
  // a header is another in each unit. Null for none.
  const FuseFunction *absl_nullable Outside(
      const FunctionDecl &f) const {
    if (const FuseFunction *own = outside_.Ours(&f)) {
      return own;
    }
    auto it = absl::c_find_if(outside_.functions(), [&](const auto &one) {
      return NameOf(one->decl) == NameOf(&f);
    });
    return it == outside_.functions().end() ? nullptr : it->get();
  }

  // What the global `d` begins with, in its unit or in one of fs/iomap.
  std::vector<const Expr *> InitializersOf(const clang::ValueDecl &d) const {
    const auto *var = llvm::dyn_cast<VarDecl>(&d);
    if (var == nullptr || !var->hasGlobalStorage()) {
      return {};
    }
    std::vector<const Expr *> all;
    if (const Expr *own = var->getAnyInitializer()) {
      all.push_back(own);
    }
    if (auto it = initializers_.find(var->getName());
        it != initializers_.end()) {
      absl::c_copy(it->second, std::back_inserter(all));
    }
    return all;
  }

  // The functions of fs/iomap that fs/fuse calls or names, and each that they
  // name.
  std::vector<const FuseFunction *> ReachedFrom(const FuseProgram &ours) const {
    std::vector<const FuseFunction *> work;
    for (const auto &f : ours.functions()) {
      for (const Stmt *s : f->stmts) {
        absl::c_copy(NamedBy(s), std::back_inserter(work));
      }
    }
    absl::c_copy(NamedInTables(ours), std::back_inserter(work));
    absl::flat_hash_set<const FuseFunction *> seen;
    std::vector<const FuseFunction *> reached;
    while (!work.empty()) {
      const FuseFunction *f = work.back();
      work.pop_back();
      if (!seen.insert(f).second) {
        continue;
      }
      reached.push_back(f);
      for (const Stmt *s : f->stmts) {
        absl::c_copy(NamedBy(s), std::back_inserter(work));
      }
    }
    return reached;
  }

  // Those that fs/fuse names in a table or another global.
  std::vector<const FuseFunction *> NamedInTables(
      const FuseProgram &ours) const {
    std::vector<const FuseFunction *> named;
    for (const VarDecl *var : ours.variables()) {
      if (var->getInit() == nullptr) {
        continue;
      }
      Statements in;
      in.TraverseStmt(var->getInit());
      for (const Stmt *s : in.all) {
        absl::c_copy(NamedBy(s), std::back_inserter(named));
      }
    }
    return named;
  }

  // What a `void *` parameter may have: what fs/fuse gave, by the parameters
  // that it gave it as, and what it did not.
  struct Given {
    absl::flat_hash_set<const VarDecl *> ours = {};
    bool others = false;
  };

  // Adds `more` to what `param` may have. Whether some of it is new.
  bool Add(const VarDecl *absl_nonnull param, const Given &more) {
    Given &has = given_[param];
    size_t before = has.ours.size();
    bool is_new = more.others && !has.others;
    has.ours.insert(more.ours.begin(), more.ours.end());
    has.others |= more.others;
    return is_new || has.ours.size() != before;
  }

  // What `e` may have, given by one of fs/iomap's.
  Given GivenIn(const Expr *absl_nonnull e,
                const clang::ASTContext &ctx) const {
    if (IsNullExpr(e, ctx)) {
      return {};
    }
    const VarDecl *var = NamedVariable(e);
    auto it = var == nullptr ? given_.end() : given_.find(var);
    return it == given_.end() ? Given{.others = true} : it->second;
  }

  // Whether fs/fuse gives `a` as a struct that is not tracked: what becomes of
  // that is not asked, but in a slot.
  bool IsOfOthers(const Expr *absl_nonnull a) const {
    QualType type = a->IgnoreParenCasts()->getType();
    return type->isPointerType() && type->getPointeeType()->isRecordType() &&
           !types_.IsTracked(type);
  }

  // Follows `call`, of `f`: whether a parameter may have more for it.
  bool FollowCall(const CallExpr *absl_nonnull call, const FuseFunction &f,
                  const FunctionDecl &callee, bool by_ours) {
    const clang::ASTContext &ctx = f.decl->getASTContext();
    bool more = false;
    for (unsigned i = 0; i < callee.getNumParams(); ++i) {
      const VarDecl *param = callee.getParamDecl(i);
      if (!IsVoidPtrType(param->getType())) {
        continue;
      }
      const Expr *a = call->getArg(i);
      if (!by_ours) {
        // A copy: Add may move what it is of.
        more |= Add(param, Given(GivenIn(a, ctx)));
      } else if (IsOfOthers(a)) {
        more |= Add(param, {.others = true});
      } else if (!IsNullExpr(a, ctx)) {
        more |= Add(param, {.ours = {param}});
      }
    }
    return more;
  }

  // Whether `ref`, of `f`, only names what is called there.
  static bool IsCallee(const DeclRefExpr *absl_nonnull ref,
                       const FuseFunction &f) {
    return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
      const auto *call = llvm::dyn_cast<CallExpr>(s);
      return call != nullptr &&
             call->getCallee()->IgnoreParenImpCasts() == ref;
    });
  }

  // Finds what the `void *` parameters of `reached` may have.
  void FollowParameters(const FuseProgram &ours,
                        const std::vector<const FuseFunction *> &reached) {
    absl::flat_hash_map<std::string_view, const FunctionDecl *> by_name;
    for (const FuseFunction *f : reached) {
      by_name.insert({NameOf(f->decl), f->decl});
      for (const clang::ParmVarDecl *param : f->decl->parameters()) {
        Add(param, {.others = !IsVoidPtrType(param->getType())});
      }
    }
    for (const auto &f : ours.functions()) {
      for (const Stmt *s : f->stmts) {
        const FunctionDecl *callee = CalleeOf(s);
        if (callee != nullptr && by_name.contains(NameOf(callee))) {
          FollowCall(llvm::cast<CallExpr>(s), *f, *by_name.at(NameOf(callee)),
                     /*by_ours=*/true);
        }
      }
      FollowPointers(*f, /*by_ours=*/true);
    }
    for (const FuseFunction *f : NamedInTables(ours)) {
      GiveAnything(*f, /*by_ours=*/true);
    }
    for (const FuseFunction *f : reached) {
      FollowPointers(*f, /*by_ours=*/false);
    }
    while (absl::c_count_if(reached, [&](const FuseFunction *absl_nonnull f) {
             return FollowCalls(*f);
           }) > 0) {
    }
  }

  // One whose address `f` takes may be given anything by who calls it.
  void FollowPointers(const FuseFunction &f, bool by_ours) {
    for (const Stmt *s : f.stmts) {
      std::vector<const FuseFunction *> named = NamedBy(s);
      if (named.empty() || IsCallee(llvm::cast<DeclRefExpr>(s), f)) {
        continue;
      }
      for (const FuseFunction *one : named) {
        GiveAnything(*one, by_ours);
      }
    }
  }

  void GiveAnything(const FuseFunction &f, bool by_ours) {
    for (const clang::ParmVarDecl *param : f.decl->parameters()) {
      Add(param, {.others = true});
      if (by_ours) {
        Add(param, {.ours = {param}});
      }
    }
  }

  bool FollowCalls(const FuseFunction &f) {
    bool more = false;
    for (const Stmt *s : f.stmts) {
      if (const FuseFunction *callee = outside_.Ours(CalleeOf(s))) {
        more |= FollowCall(llvm::cast<CallExpr>(s), f, *callee->decl,
                           /*by_ours=*/false);
      }
    }
    return more;
  }

  // The struct with a slot, or in one of those, that `type` is or points to;
  // empty for none.
  std::string PartOf(QualType type) const {
    const clang::RecordDecl *record = RecordOf(type);
    std::string name = record == nullptr ? "" : RecordKey(record);
    return carriers_.contains(name) || held_.contains(name) ? name : "";
  }
  bool IsPart(QualType type) const { return !PartOf(type).empty(); }

  // The struct with a slot that `type` is or points to; empty for none.
  std::string CarrierOf(QualType type) const {
    const clang::RecordDecl *record = RecordOf(type);
    std::string name = record == nullptr ? "" : RecordKey(record);
    return carriers_.contains(name) ? name : "";
  }
  bool Carries(QualType type) const { return !CarrierOf(type).empty(); }

  bool IsSlot(const clang::FieldDecl *absl_nonnull field) const {
    return filled_.contains(NameOfField(field));
  }

  // Asks whether `slot` may have the value `e`: nothing, or what fs/fuse gave.
  void CheckFill(const Stmt *absl_nonnull at, const std::string &slot,
                 const Expr *absl_nonnull e) {
    if (llvm::isa<clang::ImplicitValueInitExpr>(e)) {
      return;
    }
    Given given = GivenIn(e, *ctx_);
    if (given.others) {
      Refuse(at, absl::StrCat("fills ", slot));
    }
    for (const VarDecl *param : given.ours) {
      fills_[param].insert(slot);
    }
  }

  // Refuses each `void *` of fs/fuse's that is put in two slots: which of them
  // it is for, only one of them can say.
  void RefuseMixedUp() {
    for (const auto &[param, slots] : fills_) {
      if (slots.size() > 1) {
        const auto *f = llvm::cast<FunctionDecl>(param->getDeclContext());
        refused_.insert(absl::StrCat(
            outside_.FileOf(f), ":", NameOf(f), ": puts ",
            param->getName().str(), ", a void * that it is given, in ",
            absl::StrJoin(slots, " and ")));
      }
    }
  }

  // Whether `use`, a slot or a `void *` parameter, is given on by `at`, what it
  // stands in: to a parameter of one that is asked too.
  bool IsGivenOn(const Expr *absl_nonnull use,
                 const Stmt *absl_nonnull at) const {
    const FunctionDecl *callee = CalleeOf(at);
    if (callee == nullptr || outside_.Ours(callee) == nullptr) {
      return false;
    }
    const auto *call = llvm::cast<CallExpr>(at);
    for (unsigned i = 0; i < callee->getNumParams(); ++i) {
      if (call->getArg(i)->IgnoreParenImpCasts() == use) {
        return IsVoidPtrType(callee->getParamDecl(i)->getType());
      }
    }
    return false;
  }

  void CheckSlot(const MemberExpr *absl_nonnull m) {
    if (!IsSlot(FieldOf(m))) {
      return;
    }
    const Stmt *at = ParentPast(m, parent_);
    if (const auto *assign = llvm::dyn_cast<BinaryOperator>(at);
        assign != nullptr && assign->getOpcode() == clang::BO_Assign &&
        assign->getLHS()->IgnoreParens() == m) {
      CheckFill(m, NameOfField(FieldOf(m)), assign->getRHS());
      return;
    }
    if (!IsPtrComparisonParent(at, m)) {
      Refuse(m, absl::StrCat("does more with ", NameOfField(FieldOf(m)),
                             " than give it back"));
    }
  }

  void CheckParameter(const DeclRefExpr *absl_nonnull ref) {
    const VarDecl *param = NamedVariable(ref);
    auto it = param == nullptr ? given_.end() : given_.find(param);
    if (it == given_.end() || !IsVoidPtrType(param->getType())) {
      return;
    }
    if (!IsRead(ref)) {
      Refuse(ref, absl::StrCat("changes ", param->getName().str(),
                               ", a void * that it is given, or takes its "
                               "address"));
      return;
    }
    if (it->second.ours.empty()) {
      return;
    }
    const Stmt *at = ParentPast(ref, parent_);
    if (IsPtrComparisonParent(at, ref) || IsGivenOn(ref, at) ||
        FillsASlot(ref, at)) {
      return;
    }
    Refuse(ref, absl::StrCat("does more with ", param->getName().str(),
                             ", a void * that it is given, than give it back"));
  }

  // Whether `ref` stands for its value.
  bool IsRead(const DeclRefExpr *absl_nonnull ref) const {
    const Stmt *at = parent_.at(ref);
    while (llvm::isa<clang::ParenExpr>(at)) {
      at = parent_.at(at);
    }
    return llvm::isa<clang::ImplicitCastExpr>(at);
  }

  // The name of the field `name` of what `list` begins.
  static std::string FieldIn(const InitListExpr *absl_nonnull list,
                             std::string_view name) {
    return absl::StrCat(
        OwnerOf(*RecordOf(list->getType())->getDefinition()->field_begin()),
        ".", name);
  }

  // Whether `at` stores `ref` in a slot.
  bool FillsASlot(const DeclRefExpr *absl_nonnull ref,
                  const Stmt *absl_nonnull at) const {
    if (const auto *assign = llvm::dyn_cast<BinaryOperator>(at)) {
      const MemberExpr *to = MemberOf(assign->getLHS()->IgnoreParens());
      return assign->getOpcode() == clang::BO_Assign && to != nullptr &&
             IsSlot(FieldOf(to));
    }
    if (llvm::isa<clang::DesignatedInitExpr>(at)) {
      at = ParentPast(at, parent_);
    }
    const auto *list = llvm::dyn_cast<InitListExpr>(at);
    return list != nullptr && Carries(list->getType()) &&
           absl::c_any_of(FieldsOf(list), [&](const auto &field) {
             return field.second->IgnoreParenImpCasts() == ref &&
                    filled_.contains(FieldIn(list, field.first));
           });
  }

  void CheckList(const InitListExpr *absl_nonnull list) {
    if (!list->isSemanticForm() || !Carries(list->getType())) {
      return;
    }
    for (const auto &[field, value] : FieldsOf(list)) {
      if (std::string slot = FieldIn(list, field); filled_.contains(slot)) {
        CheckFill(list, slot, value);
      }
    }
  }

  // Whether `cast` gives memset a struct to fill with 0 up to its end.
  bool IsZeroedWhole(const CastExpr *absl_nonnull cast) const {
    const auto *call = llvm::dyn_cast<CallExpr>(ParentPast(cast, parent_));
    const FunctionDecl *callee =
        call == nullptr ? nullptr : call->getDirectCallee();
    QualType type = cast->getSubExpr()->getType();
    return callee != nullptr && IsMemsetName(NameOf(callee)) &&
           ConstantOf(call->getArg(1), *ctx_) == 0 &&
           ConstantOf(call->getArg(2), *ctx_) ==
               ctx_->getTypeSizeInChars(type->getPointeeType()).getQuantity();
  }

  // Whether `cast` makes a pointer one to the same type, but const or not, as
  // C does where a const pointer is compared with one that is not.
  static bool OnlyQualifies(const CastExpr *absl_nonnull cast) {
    clang::QualType from = cast->getSubExpr()->getType();
    clang::QualType to = cast->getType();
    return from->isPointerType() && to->isPointerType() &&
           cast->getCastKind() != clang::CK_LValueToRValue &&
           clang::ASTContext::hasSameUnqualifiedType(from->getPointeeType(),
                                                     to->getPointeeType());
  }

  // Whether `cast` makes a pointer of a number that is then only compared, as
  // is_signed_type does for a field of a trace event.
  bool IsComparedNumber(const CastExpr *absl_nonnull cast) const {
    const auto *in = llvm::dyn_cast<BinaryOperator>(ParentPast(cast, parent_));
    return cast->getCastKind() == clang::CK_IntegralToPointer &&
           in != nullptr && in->isComparisonOp();
  }

  void CheckCast(const CastExpr *absl_nonnull cast) {
    if (const MemberExpr *m = MemberOf(cast->getSubExpr()->IgnoreParens());
        m != nullptr && IsPart(m->getBase()->getType()) &&
        cast->getCastKind() == clang::CK_ArrayToPointerDecay) {
      Refuse(cast,
             absl::StrCat("takes the address of ", NameOfField(FieldOf(m))));
      return;
    }
    std::string of = PartOf(cast->getSubExpr()->getType());
    if (of.empty()) {
      of = PartOf(cast->getType());
    }
    if (of.empty() || IsZeroedWhole(cast) || OnlyQualifies(cast) ||
        IsComparedNumber(cast)) {
      return;
    }
    switch (cast->getCastKind()) {
      case clang::CK_NullToPointer:
      case clang::CK_PointerToBoolean:
        return;
      case clang::CK_LValueToRValue:
        if (!cast->getType()->isRecordType() || !Carries(cast->getType())) {
          return;
        }
        break;
      default:
        break;
    }
    Refuse(cast, absl::StrCat("casts or copies a struct ", of));
  }

  // The address of a field, of which another could be reached.
  void CheckAddress(const UnaryOperator *absl_nonnull u) {
    const MemberExpr *m = u->getOpcode() == clang::UO_AddrOf
                              ? MemberOf(u->getSubExpr()->IgnoreParens())
                              : nullptr;
    if (m == nullptr || !IsPart(m->getBase()->getType()) ||
        m->getType()->isRecordType() || IsSlot(FieldOf(m))) {
      return;
    }
    Refuse(u, absl::StrCat("takes the address of ", NameOfField(FieldOf(m))));
  }

  // Whether `s` gets at another struct from the address of one with a slot.
  bool Steps(const Stmt *absl_nonnull s) const {
    if (const auto *at = llvm::dyn_cast<clang::ArraySubscriptExpr>(s)) {
      return IsPart(at->getType());
    }
    if (const auto *u = llvm::dyn_cast<UnaryOperator>(s)) {
      return u->isIncrementDecrementOp() && IsPart(u->getType());
    }
    const auto *op = llvm::dyn_cast<BinaryOperator>(s);
    return op != nullptr && IsPart(op->getType()) &&
           (op->isAdditiveOp() || op->isCompoundAssignmentOp());
  }

  // One called through a pointer is fs/fuse's, or one that ReachedFrom has.
  void CheckCall(const CallExpr *absl_nonnull call) {
    const FunctionDecl *callee = call->getDirectCallee();
    if (callee != nullptr && IsAsked(*callee)) {
      for (unsigned i = callee->getNumParams(); i < call->getNumArgs(); ++i) {
        if (Carries(call->getArg(i)->getType())) {
          Refuse(call, absl::StrCat("gives ", NameOf(callee),
                                    " a struct with a slot that no parameter "
                                    "of it names"));
        }
      }
      return;
    }
    CheckTaken(call);
    if (callee == nullptr ||
        absl::c_none_of(call->arguments(), [&](const Expr *absl_nonnull a) {
          return Carries(a->IgnoreParenCasts()->getType());
        })) {
      return;
    }
    if (const KernelFunction *row = outside_.RowOf(*callee);
        row != nullptr && row->does == Handling::kWritesOver) {
      Refuse(call, absl::StrCat("lets ", NameOf(callee),
                                " write over a struct with a slot"));
    }
    if (!outside_.IsKnown(*callee)) {
      Refuse(call,
             absl::StrCat("gives a struct with a slot to ", NameOf(callee),
                          " of ", outside_.FileOf(callee), " as ",
                          callee->getType().getAsString(),
                          ", which kernel_functions.cc does not have; read its "
                          "source and add a row"));
    }
  }

  // What `e` gives is what nobody has read, if it is a struct with a slot.
  void CheckTaken(const Expr *absl_nonnull e) {
    if (e->getType()->isRecordType() && Carries(e->getType())) {
      Refuse(e, "takes a struct with a slot from who is not asked");
    }
  }

  void Check(const Stmt *absl_nonnull s) {
    if (Steps(s)) {
      Refuse(s, "steps from a struct with a slot to another");
    }
    if (llvm::isa<clang::GCCAsmStmt>(s)) {
      if (absl::c_any_of(s->children(), [&](const Stmt *absl_nonnull in) {
            return Carries(
                llvm::cast<Expr>(in)->IgnoreParenCasts()->getType());
          })) {
        Refuse(s, "gives a struct with a slot to assembly");
      }
    } else if (const auto *m = llvm::dyn_cast<MemberExpr>(s)) {
      CheckSlot(m);
    } else if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(s)) {
      CheckParameter(ref);
    } else if (const auto *list = llvm::dyn_cast<InitListExpr>(s)) {
      CheckList(list);
    } else if (const auto *cast = llvm::dyn_cast<CastExpr>(s)) {
      CheckCast(cast);
    } else if (const auto *u = llvm::dyn_cast<UnaryOperator>(s)) {
      CheckAddress(u);
    } else if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
      CheckCall(call);
    } else if (const auto *next = llvm::dyn_cast<clang::VAArgExpr>(s)) {
      CheckTaken(next);
    }
  }

  const FuseProgram &outside_;
  const TrackedTypes &types_;
  const absl::flat_hash_set<std::string> &filled_;
  // The structs with a slot of `filled_`, and those with one of these in them.
  absl::flat_hash_set<std::string> carriers_;
  // The structs in one that has a slot itself, and that.
  absl::flat_hash_set<std::string> held_;
  // The names of the functions of fs/fuse, and of those of fs/iomap that other
  // units may call.
  absl::flat_hash_set<std::string_view> asked_;
  // The parameters of fs/iomap's functions that are asked.
  absl::flat_hash_map<const VarDecl *, Given> given_;
  // The slots that what fs/fuse gives as each of them is put in.
  absl::flat_hash_map<const VarDecl *, absl::btree_set<std::string>> fills_;
  // What the globals that all of fs/iomap may name begin with, by their name.
  absl::flat_hash_map<std::string, std::vector<const Expr *>> initializers_;
  absl::btree_set<std::string> refused_;

  // Of the function or variable that is asked.
  std::string where_;
  const clang::ASTContext *absl_nonnull ctx_ = nullptr;
  ParentMap parent_;
};

// The slots that `f` fills with what a caller gives it as a void *.
void AddSlotsFilledBy(const FunctionDecl *absl_nonnull f,
                      SyntaxGateConfig &cfg) {
  Statements body;
  body.TraverseStmt(f->getBody());
  for (const Stmt *s : body.all) {
    const auto *list = llvm::dyn_cast<InitListExpr>(s);
    if (list == nullptr || !list->isSemanticForm() ||
        !list->getType()->isRecordType()) {
      continue;
    }
    for (const auto &[field, value] : FieldsOf(list)) {
      const auto *param =
          llvm::dyn_cast_or_null<clang::ParmVarDecl>(NamedVariable(value));
      if (param != nullptr && IsVoidPtrType(param->getType())) {
        cfg.slots_filled_by[absl::StrCat(NameOf(f), " ",
                                         param->getFunctionScopeIndex())] =
            absl::StrCat(RecordKey(list->getType()->getAsRecordDecl()), ".",
                         field);
      }
    }
  }
}

void AddCallerOpaqueSlots(const FunctionDecl *absl_nonnull f,
                          SyntaxGateConfig &cfg) {
  for (const clang::ParmVarDecl *p : f->parameters()) {
    const clang::RecordDecl *r = RecordOf(p->getType());
    if (r == nullptr || r->getDefinition() == nullptr) {
      continue;
    }
    for (const clang::FieldDecl *fd : r->getDefinition()->fields()) {
      if (IsVoidPtrType(fd->getType())) {
        cfg.opaque_slots.insert(NameOfField(fd));
      }
    }
  }
}

absl::flat_hash_set<std::string_view> DirectCalleesOf(const FuseProgram &prog) {
  absl::flat_hash_set<std::string_view> names;
  for (const auto &fp : prog.functions()) {
    for (const Stmt *s : fp->stmts) {
      if (const FunctionDecl *cf = CalleeOf(s); cf != nullptr) {
        names.insert(NameOf(cf));
      }
    }
  }
  return names;
}

// The `void *` slots that `gate` saw an object stored in, or a file.
absl::flat_hash_set<std::string> FilledSlots(const SyntaxGateResult &gate,
                                             const TrackedTypes &types) {
  absl::flat_hash_set<std::string> filled;
  for (const OpaqueStoreRecord &store : gate.opaque_stores) {
    if (!store.is_null && types.IsTracked(store.rhs_type)) {
      filled.insert(store.slot);
    }
  }
  return filled;
}

}  // namespace

absl::btree_set<std::string> OutsideSlotRefusals(
    const FuseProgram &ours, const FuseProgram &outside,
    const TrackedTypes &types, const absl::flat_hash_set<std::string> &filled) {
  return OutsideSlots(outside, types, filled).Refusals(ours);
}

SyntaxGateResult RunGateWithOutside(const FuseProgram &ours,
                                    const FuseProgram &outside,
                                    const TrackedTypes &types,
                                    SyntaxGateConfig config) {
  absl::flat_hash_set<std::string_view> called = DirectCalleesOf(ours);
  for (const auto &f : outside.functions()) {
    if (!f->where.starts_with("fs/iomap/")) {
      continue;
    }
    config.caller_defs.insert(std::string(NameOf(f->decl)));
    if (f->decl->isExternallyVisible() && called.contains(NameOf(f->decl))) {
      AddCallerOpaqueSlots(f->decl, config);
      AddSlotsFilledBy(f->decl, config);
    }
  }
  SyntaxGateResult gate = RunSyntaxGate(ours, types, config);
  gate.refusals.merge(
      OutsideSlotRefusals(ours, outside, types, FilledSlots(gate, types)));
  return gate;
}

}  // namespace dcfs

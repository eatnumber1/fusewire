// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/counted_code.h"

#include <array>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/SourceManager.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::Expr;
using clang::FunctionDecl;
using clang::Stmt;
using clang::VarDecl;

// The function that `s` names; null when it names none.
const FunctionDecl *absl_nullable FunctionIn(const Stmt *absl_nonnull s) {
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
  return ref == nullptr ? nullptr
                        : llvm::dyn_cast<FunctionDecl>(ref->getDecl());
}

// The local variable that `e` is; null when it is none.
const VarDecl *absl_nullable LocalIn(const Expr *absl_nonnull e) {
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(e);
  const auto *var =
      ref == nullptr ? nullptr : llvm::dyn_cast<VarDecl>(ref->getDecl());
  return var != nullptr && var->hasLocalStorage() ? var : nullptr;
}

// EXPORT_SYMBOL's, which the linker discards.
bool IsDiscarded(const VarDecl *absl_nonnull var) {
  const auto *section = var->getAttr<clang::SectionAttr>();
  return section != nullptr && section->getName() == ".discard.addressable";
}

// Whether `name` is of a function that writes so many bytes.
bool IsByteCall(std::string_view name) {
  constexpr std::array<std::string_view, 3> kCalls = {"memcpy", "memmove",
                                                      "memset"};
  return absl::c_any_of(kCalls, [&](std::string_view call) {
    return absl::EndsWith(name, call);
  });
}

// The uses of a count by the functions that are followed, and what kfree has.
absl::flat_hash_set<const Stmt *> FollowedIn(
    const std::vector<const Stmt *> &statements) {
  absl::flat_hash_set<const Stmt *> followed;
  for (const Stmt *s : statements) {
    const FunctionDecl *callee = CalleeOf(s);
    if (callee != nullptr && IsCountCall(NameOf(callee))) {
      followed.insert(CountIn(llvm::cast<clang::CallExpr>(s)));
    }
    if (callee != nullptr && NameOf(callee) == "kfree") {
      followed.insert(llvm::cast<clang::CallExpr>(s)->getArg(0));
    }
  }
  return followed;
}

}  // namespace

bool IsCountCall(std::string_view name) {
  constexpr std::array<std::string_view, 4> kCalls = {
      "refcount_inc", "refcount_dec_and_test", "refcount_set", "refcount_read"};
  return absl::c_linear_search(kCalls, name);
}

bool IsZeroedAllocation(std::string_view name) {
  return name == "kzalloc_noprof" || name == "_kzalloc_noprof";
}

std::vector<const Expr *> GivenTo(const VarDecl *absl_nonnull var,
                                  const std::vector<const Stmt *> &stmts) {
  std::vector<const Expr *> given;
  if (var->hasInit()) {
    given.push_back(var->getInit());
  }
  for (const Stmt *s : stmts) {
    const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
    if (assign != nullptr && assign->getOpcode() == clang::BO_Assign &&
        LocalIn(assign->getLHS()->IgnoreParens()) == var) {
      given.push_back(assign->getRHS());
    }
  }
  return given;
}

namespace {

// Whether `s` may give `var` a value, and is no `=`.
bool MayChange(const Stmt *absl_nonnull s, const VarDecl *absl_nonnull var) {
  auto is = [&](const Stmt *absl_nonnull one) {
    return LocalIn(llvm::cast<Expr>(one)->IgnoreParens()) == var;
  };
  if (const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s)) {
    return (unary->getOpcode() == clang::UO_AddrOf ||
            unary->isIncrementDecrementOp()) &&
           is(unary->getSubExpr());
  }
  if (const auto *assign = llvm::dyn_cast<clang::CompoundAssignOperator>(s)) {
    return is(assign->getLHS());
  }
  return llvm::isa<clang::AsmStmt>(s) && absl::c_any_of(s->children(), is);
}

// Adds `from`, which is `var`, where that has what nobody here gave it, and
// what it was given to `work`.
void AddGiven(const Expr *absl_nonnull from, const VarDecl *absl_nonnull var,
              const std::vector<const Stmt *> &stmts, Sources &sources,
              std::vector<const Expr *> &work) {
  std::vector<const Expr *> given = GivenTo(var, stmts);
  bool is_parameter = llvm::isa<clang::ParmVarDecl>(var);
  if (is_parameter) {
    sources.found.push_back(from);
  }
  if ((given.empty() && !is_parameter) ||
      absl::c_any_of(stmts, [&](const Stmt *absl_nonnull s) {
        return MayChange(s, var);
      })) {
    sources.unknown.push_back(from);
  }
  absl::c_copy(given, std::back_inserter(work));
}

}  // namespace

Sources SourcesOf(const Expr *absl_nonnull e,
                  const std::vector<const Stmt *> &stmts,
                  const clang::ASTContext &context) {
  Sources sources;
  std::vector<const Expr *> work = {e};
  absl::flat_hash_set<const VarDecl *> seen;
  while (!work.empty()) {
    const Expr *from = work.back()->IgnoreParenCasts();
    work.pop_back();
    const auto *block = llvm::dyn_cast<clang::StmtExpr>(from);
    const VarDecl *var = LocalIn(from);
    const FunctionDecl *callee = CalleeOf(from);
    if (const Expr *last = block == nullptr ? nullptr : LastOf(block)) {
      work.push_back(last);
    } else if (var != nullptr) {
      if (seen.insert(var).second) {
        AddGiven(from, var, stmts, sources, work);
      }
    } else if ((callee == nullptr || !IsZeroedAllocation(NameOf(callee))) &&
               ConstantOf(from, context) != 0) {
      sources.found.push_back(from);
    }
  }
  return sources;
}

const clang::MemberExpr *absl_nullable CountIn(
    const clang::CallExpr *absl_nonnull call) {
  const Expr *to = AddressedBy(call->getArg(0));
  return to == nullptr ? nullptr : MemberOf(to);
}

namespace {

// The variable that `e` is a part of what it points to, or is; null when it is
// of none.
const VarDecl *absl_nullable RootOf(const Expr *absl_nonnull e) {
  const Expr *at = e->IgnoreParenImpCasts();
  while (const auto *member = llvm::dyn_cast<clang::MemberExpr>(at)) {
    at = member->getBase()->IgnoreParenImpCasts();
  }
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(at);
  return ref == nullptr ? nullptr : llvm::dyn_cast<VarDecl>(ref->getDecl());
}

// Whether `s` takes an address in what `var` points to.
bool TakesAddressIn(const Stmt *absl_nonnull s,
                    const VarDecl *absl_nonnull var) {
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s);
  const auto *cast = llvm::dyn_cast<clang::CastExpr>(s);
  const Expr *of = nullptr;
  if (unary != nullptr && unary->getOpcode() == clang::UO_AddrOf) {
    of = unary->getSubExpr();
  } else if (cast != nullptr &&
             cast->getCastKind() == clang::CK_ArrayToPointerDecay) {
    of = cast->getSubExpr();
  }
  return of != nullptr && RootOf(of) == var;
}

}  // namespace

bool CountedCode::MayKeep(const FunctionDecl *absl_nullable callee,
                          unsigned index) const {
  const FunctionDecl *known = callee;
  if (known == nullptr) {
    return true;
  }
  if (std::string_view name = NameOf(known);
      absl::EndsWith(name, "memset") || name == kSendsAndWaits) {
    return false;
  }
  // Of other units no statements are kept.
  const FunctionDecl *body = Defined(known);
  if (!statements_.contains(body) || index >= body->getNumParams()) {
    return true;
  }
  const VarDecl *given = body->getParamDecl(index);
  // Each place that names it but for those that load or store by it.
  int loose = 0;
  for (const Stmt *s : StatementsOf(body)) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
    if (ref != nullptr && ref->getDecl() == given) {
      ++loose;
    } else if (member != nullptr && member->isArrow() &&
               LocalIn(member->getBase()->IgnoreParenImpCasts()) == given) {
      --loose;
    } else if (TakesAddressIn(s, given)) {
      return true;
    }
  }
  return loose != 0;
}

CountedCode::CountedCode(const clang::FieldDecl *absl_nonnull count,
                         std::span<clang::ASTContext *const> units,
                         std::span<clang::ASTContext *const> callers,
                         std::string_view root)
    : count_(NameOfField(count)),
      object_(OwnerOf(count)),
      root_(absl::StrCat(root, "/")) {
  for (const clang::FieldDecl *field : count->getParent()->fields()) {
    if (!field->getType()->isPointerType() ||
        !MayHold(field->getType()->getPointeeType(), "fuse_args")) {
      continue;
    }
    if (!sent_.empty()) {
      refused_.insert("it has two objects to send");
    }
    sent_ = NameOfField(field);
  }
  if (sent_.empty()) {
    refused_.insert("it has no pointer to what is sent");
  }
  for (const clang::ASTContext *unit : units) {
    AddUnit(*unit, /*ours=*/true);
  }
  for (const clang::ASTContext *unit : callers) {
    AddUnit(*unit, /*ours=*/false);
  }
  Spread(handlers_,
         [&](const Stmt *absl_nonnull s) { return MattersToHandles(s); });
}

void CountedCode::AddUnit(const clang::ASTContext &unit, bool ours) {
  for (const clang::Decl *d : unit.getTranslationUnitDecl()->decls()) {
    if (const auto *var = llvm::dyn_cast<VarDecl>(d)) {
      AddTable(var);
    } else if (const auto *f = llvm::dyn_cast<FunctionDecl>(d)) {
      AddFunction(f, ours);
    } else if (const auto *record = llvm::dyn_cast<clang::RecordDecl>(d);
               ours && record != nullptr && record->isCompleteDefinition()) {
      records_.push_back(unit.getCanonicalTagType(record));
    }
  }
}

void CountedCode::AddTable(const VarDecl *absl_nonnull var) {
  if (!var->hasInit() || IsDiscarded(var)) {
    return;
  }
  std::vector<TableEntry> entries;
  std::vector<std::pair<std::string, const Expr *>> work = {
      {"", var->getInit()}};
  while (!work.empty()) {
    auto [field, e] = work.back();
    work.pop_back();
    const auto *list = llvm::dyn_cast<clang::InitListExpr>(e);
    if (list != nullptr && list->getType()->isRecordType()) {
      absl::c_copy(FieldsOf(list), std::back_inserter(work));
      continue;
    }
    Statements statements;
    statements.TraverseStmt(e);
    for (const Stmt *s : statements.all) {
      if (const FunctionDecl *f = FunctionIn(s)) {
        entries.push_back({.field = field, .function = f});
      }
    }
  }
  if (!entries.empty()) {
    tables_.push_back(var->getCanonicalDecl());
    entries_.emplace(var->getCanonicalDecl(), std::move(entries));
  }
}

void CountedCode::AddFunction(const FunctionDecl *absl_nonnull f, bool ours) {
  if (!f->doesThisDeclarationHaveABody()) {
    return;
  }
  if (f->isExternallyVisible() && !f->isInlined()) {
    extern_.try_emplace(f->getName().str(), f);
  }
  if (ours) {
    Statements statements;
    statements.TraverseDecl(f);
    functions_.push_back(f);
    statements_.emplace(f, std::move(statements.all));
  }
}

std::string CountedCode::WhereOf(const clang::NamedDecl *absl_nonnull d) const {
  const clang::SourceManager &sm = d->getASTContext().getSourceManager();
  std::string_view file = sm.getPresumedLoc(d->getLocation()).getFilename();
  absl::ConsumePrefix(&file, root_);
  return absl::StrCat(file, ":", d->getName().str());
}

const FunctionDecl *absl_nullable CountedCode::Defined(
    const FunctionDecl *absl_nullable f) const {
  if (f == nullptr) {
    return nullptr;
  }
  if (const FunctionDecl *own = f->getDefinition()) {
    return own;
  }
  auto it = extern_.find(f->getName().str());
  return it == extern_.end() ? nullptr : it->second;
}

std::span<const TableEntry> CountedCode::EntriesOf(
    const VarDecl *absl_nonnull var) const {
  auto it = entries_.find(var->getCanonicalDecl());
  return it == entries_.end() ? std::span<const TableEntry>() : it->second;
}

void CountedCode::SetHolders(absl::btree_set<std::string> holders) {
  holders_ = std::move(holders);
  wholes_.clear();
  absl::c_copy_if(records_, std::back_inserter(wholes_),
                  [&](clang::QualType type) { return MayHoldReference(type); });
  relevant_.clear();
  Spread(relevant_, [&](const Stmt *absl_nonnull s) { return Matters(s); });
}

void CountedCode::Spread(
    absl::flat_hash_set<const FunctionDecl *> &found,
    absl::FunctionRef<bool(const Stmt *absl_nonnull)> matters) const {
  for (bool more = true; more;) {
    more = false;
    for (const FunctionDecl *f : functions_) {
      if (!found.contains(f) && absl::c_any_of(StatementsOf(f), matters)) {
        found.insert(f);
        more = true;
      }
    }
  }
}

bool CountedCode::MattersToHandles(const Stmt *absl_nonnull s) const {
  if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(s)) {
    return NameOfField(FieldOf(member)) == kHandle;
  }
  const FunctionDecl *callee = CalleeOf(s);
  return callee != nullptr &&
         (NameOf(callee) == kSendsInBackground || UsesHandle(Defined(callee)));
}

std::vector<std::pair<std::string, int64_t>> CountedCode::HoldersIn(
    clang::QualType pointer) const {
  std::vector<std::pair<std::string, int64_t>> found;
  std::vector<std::pair<const clang::RecordDecl *, int64_t>> work;
  auto add = [&](clang::QualType type, int64_t at) {
    const clang::RecordDecl *record = type->getAsRecordDecl();
    record = record == nullptr ? nullptr : record->getDefinition();
    if (record != nullptr) {
      work.emplace_back(record, at);
    }
  };
  if (pointer->isPointerType()) {
    add(pointer->getPointeeType(), 0);
  }
  while (!work.empty()) {
    auto [record, start] = work.back();
    work.pop_back();
    for (const clang::FieldDecl *absl_nonnull field : record->fields()) {
      int64_t at = start + OffsetOf(field);
      if (std::string name = NameOfField(field); IsHolder(name)) {
        found.emplace_back(std::move(name), at);
      }
      add(field->getType(), at);
    }
  }
  return found;
}

bool CountedCode::IsPartOfHolder(clang::QualType pointer) const {
  const clang::RecordDecl *part =
      pointer->isPointerType() ? pointer->getPointeeType()->getAsRecordDecl()
                               : nullptr;
  return part == nullptr ||
         (HoldersIn(pointer).empty() &&
          absl::c_any_of(wholes_, [&](clang::QualType whole) {
            return MayHold(whole, std::string_view(part->getName()));
          }));
}

bool CountedCode::IsObject(clang::QualType pointer) const {
  return pointer->isPointerType() && IsRecord(pointer, object_);
}

bool CountedCode::GivesFile(
    const clang::BinaryOperator *absl_nonnull assign) const {
  const clang::MemberExpr *to = MemberOf(assign->getLHS());
  clang::QualType from = assign->getRHS()->IgnoreParenCasts()->getType();
  return to != nullptr && NameOfField(FieldOf(to)) == kPrivateData &&
         (IsObject(from) || from->isVoidPointerType());
}

bool CountedCode::MayHoldReference(clang::QualType type) const {
  return absl::c_any_of(holders_, [&](std::string_view holder) {
    return MayHold(type, holder.substr(0, holder.find('.')));
  });
}

bool CountedCode::NamesRelevant(
    const clang::DeclRefExpr *absl_nonnull ref) const {
  if (const auto *f = llvm::dyn_cast<FunctionDecl>(ref->getDecl())) {
    return IsRelevant(Defined(f));
  }
  const auto *var = llvm::dyn_cast<VarDecl>(ref->getDecl());
  return var != nullptr &&
         absl::c_any_of(EntriesOf(var), [&](const TableEntry &entry) {
           return IsRelevant(Defined(entry.function));
         });
}

// Whether a function with `s` has to do with the count: it names the count or
// what is sent, stores in a field that holds a reference, or names a function
// that has to do with it, or a table with one.
bool CountedCode::Matters(const Stmt *absl_nonnull s) const {
  if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(s)) {
    std::string name = NameOfField(FieldOf(member));
    return name == count_ || name == sent_;
  }
  if (const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
      assign != nullptr && assign->isAssignmentOp()) {
    const clang::MemberExpr *to = MemberOf(assign->getLHS());
    return GivesFile(assign) ||
           (to != nullptr && IsHolder(NameOfField(FieldOf(to))));
  }
  if (const auto *list = llvm::dyn_cast<clang::InitListExpr>(s)) {
    return MayHoldReference(list->getType());
  }
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
  return ref != nullptr && NamesRelevant(ref);
}

std::vector<const Expr *> CountedCode::UnzeroedIn(
    const clang::CastExpr *absl_nonnull cast,
    const FunctionDecl *absl_nonnull f) const {
  Sources sources;
  if (cast->getCastKind() == clang::CK_BitCast &&
      cast->getSubExpr()->getType()->isVoidPointerType() &&
      MayHoldReference(cast->getType()->getPointeeType())) {
    sources =
        SourcesOf(cast->getSubExpr(), StatementsOf(f), f->getASTContext());
  }
  // A parameter, a field and container_of's are no new memory.
  std::erase_if(sources.found, [](const Expr *absl_nonnull from) {
    return llvm::isa<clang::MemberExpr, clang::BinaryOperator,
                     clang::UnaryOperator>(from) ||
           LocalIn(from) != nullptr;
  });
  absl::c_copy(sources.unknown, std::back_inserter(sources.found));
  return sources.found;
}

// Whether two of a struct of `type` would have one reference: it holds one, or
// is an object with the count, or a file, which has one in private_data.
bool CountedCode::HasReference(clang::QualType type) const {
  return MayHoldReference(type) || MayHold(type, object_) ||
         MayHold(type, "file");
}

// Whether `s` has the bytes of a struct with a reference, which is copied, or
// written over, whole.
bool CountedCode::CopiesReference(const Stmt *absl_nonnull s) const {
  if (const auto *cast = llvm::dyn_cast<clang::CastExpr>(s)) {
    return cast->getCastKind() == clang::CK_LValueToRValue &&
           cast->getType()->isRecordType() && HasReference(cast->getType());
  }
  if (const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s)) {
    return assign->isAssignmentOp() && assign->getType()->isRecordType() &&
           HasReference(assign->getType());
  }
  const FunctionDecl *callee = CalleeOf(s);
  return callee != nullptr && IsByteCall(NameOf(callee)) &&
         absl::c_any_of(llvm::cast<clang::CallExpr>(s)->arguments(),
                        [&](const Expr *absl_nonnull e) {
                          clang::QualType type =
                              e->IgnoreParenCasts()->getType();
                          return type->isPointerType() &&
                                 HasReference(type->getPointeeType());
                        });
}

// Whether `s` declares a variable that holds a reference, and gives it no
// value.
bool CountedCode::DeclaresHolder(const Stmt *absl_nonnull s) const {
  const auto *decls = llvm::dyn_cast<clang::DeclStmt>(s);
  return decls != nullptr &&
         absl::c_any_of(decls->decls(), [&](const clang::Decl *absl_nonnull d) {
           const auto *var = llvm::dyn_cast<VarDecl>(d);
           return var != nullptr && !var->hasInit() && var->hasLocalStorage() &&
                  MayHoldReference(var->getType());
         });
}

// Whether `s` has a struct that holds a reference as something else, through
// which the reference may be copied, or stored, with nobody seeing it.
bool CountedCode::RenamesHolder(const Stmt *absl_nonnull s) const {
  const auto *cast = llvm::dyn_cast<clang::CastExpr>(s);
  if (cast == nullptr || (cast->getCastKind() != clang::CK_BitCast &&
                          cast->getCastKind() != clang::CK_PointerToIntegral)) {
    return false;
  }
  clang::QualType from = cast->getSubExpr()->getType();
  return from->isPointerType() && MayHoldReference(from->getPointeeType());
}

// Whether `field` may be a reference that a struct holds under another name,
// or is one whose struct has no name to know it by.
bool CountedCode::SharesHolder(
    const clang::FieldDecl *absl_nonnull field) const {
  const clang::RecordDecl *in = field->getParent();
  if (IsHolder(NameOfField(field))) {
    return in->isUnion() || in->getIdentifier() == nullptr;
  }
  clang::QualType whole = field->getASTContext().getCanonicalTagType(in);
  return in->isUnion() && MayHoldReference(whole) &&
         !MayHoldReference(field->getType());
}

// WhyNot of a field, whose use is `followed` or not.
std::string_view CountedCode::WhyNotField(
    const clang::FieldDecl *absl_nonnull field, bool followed) const {
  if (SharesHolder(field)) {
    return "may be a field that holds a reference, in a union or a struct "
           "with no name";
  }
  return NameOfField(field) == count_ && !followed
             ? "is the count, used in a way that is not followed"
             : "";
}

std::string_view CountedCode::WhyNot(
    const Stmt *absl_nonnull s,
    const absl::flat_hash_set<const Stmt *> &followed) const {
  if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(s)) {
    return WhyNotField(FieldOf(member), followed.contains(member));
  }
  if (const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s)) {
    const Expr *to = AddressedBy(unary);
    const clang::MemberExpr *field = to == nullptr ? nullptr : MemberOf(to);
    std::string name = field == nullptr ? "" : NameOfField(FieldOf(field));
    return !name.empty() &&
                   (name == sent_ || name == kEndField || IsHolder(name))
               ? "is the address of a field that is followed by its name"
               : "";
  }
  if (CopiesReference(s)) {
    return "copies, or writes over, a struct with a reference in it";
  }
  if (RenamesHolder(s) && !followed.contains(s)) {
    return "has a struct that holds a reference as something else";
  }
  return DeclaresHolder(s) ? "has a field that holds a reference, and no value"
                           : "";
}

namespace {

// The handle that `e` is, as it is read or stored; null for none.
const clang::MemberExpr *absl_nullable HandleIn(const Expr *absl_nonnull e) {
  const clang::MemberExpr *member = MemberOf(e);
  return member != nullptr && NameOfField(FieldOf(member)) == kHandle ? member
                                                                      : nullptr;
}

// Adds to `stored` the handles that `s` stores in a field, or what is stored in
// one.
void AddStored(const Stmt *absl_nonnull s,
               absl::flat_hash_set<const Stmt *> &stored) {
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
  if (assign != nullptr && assign->getOpcode() == clang::BO_Assign &&
      MemberOf(assign->getLHS()) != nullptr) {
    stored.insert(HandleIn(assign->getLHS()));
    stored.insert(HandleIn(assign->getRHS()));
  }
  if (const auto *list = llvm::dyn_cast<clang::InitListExpr>(s)) {
    for (const Expr *one : list->inits()) {
      stored.insert(HandleIn(one));
    }
  }
}

}  // namespace

absl::btree_set<std::string> CountedCode::HandlesUnfollowed() const {
  absl::btree_set<std::string> found;
  for (const FunctionDecl *f : functions_) {
    absl::flat_hash_set<const Stmt *> stored;
    for (const Stmt *s : StatementsOf(f)) {
      AddStored(s, stored);
    }
    for (const Stmt *s : StatementsOf(f)) {
      const auto *e = llvm::dyn_cast<clang::MemberExpr>(s);
      if (e != nullptr && HandleIn(e) != nullptr && !stored.contains(e)) {
        found.insert(absl::StrCat(WhereOf(f), ": `",
                                  SourceText(*e, f->getASTContext()),
                                  "` is a handle that is used in another way "
                                  "than to store it in a field"));
      }
    }
  }
  return found;
}

absl::btree_set<std::string> CountedCode::Unfollowed() const {
  absl::btree_set<std::string> found;
  for (const FunctionDecl *f : functions_) {
    auto add = [&](const Stmt *absl_nonnull s, std::string_view why) {
      found.insert(absl::StrCat(WhereOf(f), ": `",
                                SourceText(*s, f->getASTContext()), "` ", why));
    };
    absl::flat_hash_set<const Stmt *> followed = FollowedIn(StatementsOf(f));
    for (const Stmt *s : StatementsOf(f)) {
      if (std::string_view why = WhyNot(s, followed); !why.empty()) {
        add(s, why);
      }
      const auto *cast = llvm::dyn_cast<clang::CastExpr>(s);
      if (cast == nullptr) {
        continue;
      }
      for (const Expr *from : UnzeroedIn(cast, f)) {
        add(from,
            "is memory for a struct that holds a reference, and is not "
            "known to have 0 in it");
      }
    }
  }
  return found;
}

}  // namespace dcfs

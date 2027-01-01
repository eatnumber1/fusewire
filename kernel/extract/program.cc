// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/program.h"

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
#include "absl/container/flat_hash_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclBase.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/SourceLocation.h"
#include "clang/Basic/SourceManager.h"
#include "kernel/extract/kernel_functions.h"
#include "kernel/extract/read_bodies.h"
#include "llvm/Support/Casting.h"

namespace dcfs {

bool Statements::VisitStmt(const clang::Stmt *absl_nonnull s) {
  if (seen_.insert(s).second) {
    all.push_back(s);
  }
  return true;
}

const clang::RecordDecl *absl_nullable RecordOf(clang::QualType type) {
  clang::QualType to = type->isPointerType() ? type->getPointeeType() : type;
  return to.getCanonicalType()->getAsRecordDecl();
}

bool IsRecord(clang::QualType type, std::string_view name) {
  const clang::RecordDecl *record = RecordOf(type);
  return record != nullptr && std::string_view(record->getName()) == name;
}

const clang::FieldDecl *absl_nonnull FieldOf(
    const clang::MemberExpr *absl_nonnull member) {
  return llvm::cast<clang::FieldDecl>(member->getMemberDecl());
}

std::string_view OwnerOf(const clang::FieldDecl *absl_nonnull field) {
  const clang::RecordDecl *record = field->getParent();
  while (record->getName().empty()) {
    const auto *outer =
        llvm::dyn_cast<clang::RecordDecl>(record->getDeclContext());
    if (outer == nullptr) {
      return "";
    }
    record = outer;
  }
  return record->getName();
}

const clang::VarDecl *absl_nullable NamedVariable(
    const clang::Expr *absl_nonnull e) {
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(e->IgnoreParenCasts());
  return ref == nullptr ? nullptr
                        : llvm::dyn_cast<clang::VarDecl>(ref->getDecl());
}

const clang::FunctionDecl *absl_nullable CalleeOf(
    const clang::Stmt *absl_nonnull s) {
  const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
  return call == nullptr ? nullptr : call->getDirectCallee();
}

std::string_view NameOf(const clang::FunctionDecl *absl_nonnull f) {
  return f->getName();
}

std::vector<const clang::FunctionDecl *> CleanupsOf(const clang::Stmt &s) {
  std::vector<const clang::FunctionDecl *> cleanups;
  if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(&s)) {
    for (const clang::Decl *d : declared->decls()) {
      if (const auto *cleanup = d->getAttr<clang::CleanupAttr>()) {
        cleanups.push_back(cleanup->getFunctionDecl());
      }
    }
  }
  return cleanups;
}

absl::btree_map<std::string, const clang::Expr *> FieldsOf(
    const clang::InitListExpr *absl_nonnull list) {
  absl::btree_map<std::string, const clang::Expr *> fields;
  if (const clang::FieldDecl *one = list->getInitializedFieldInUnion()) {
    fields[one->getName().str()] = list->getInit(0);
    return fields;
  }
  unsigned index = 0;
  for (const clang::FieldDecl *field :
       list->getType()->getAsRecordDecl()->getDefinition()->fields()) {
    if (!field->isUnnamedBitField()) {
      fields[field->getName().str()] = list->getInit(index++);
    }
  }
  return fields;
}

FuseProgram::FuseProgram(std::span<clang::ASTContext *const> units,
                         std::string_view root,
                         std::span<const std::string_view> within,
                         std::optional<std::span<const KernelFunction>> known,
                         std::span<clang::ASTContext *const> bodies)
    : root_(absl::StrCat(root, "/")),
      known_(known),
      bodies_([this](const clang::FunctionDecl &f) {
        return WrittenRowOf(f);
      }, bodies) {
  for (const clang::ASTContext *unit : units) {
    for (const clang::Decl *decl : unit->getTranslationUnitDecl()->decls()) {
      if (const auto *var = llvm::dyn_cast<clang::VarDecl>(decl)) {
        variables_.push_back(var);
      }
      const auto *f = llvm::dyn_cast<clang::FunctionDecl>(decl);
      if (f == nullptr || !f->doesThisDeclarationHaveABody() ||
          absl::c_none_of(within, [&](std::string_view one) {
            return absl::StartsWith(FileOf(f), one);
          })) {
        continue;
      }
      Statements statements;
      statements.TraverseDecl(f);
      functions_.push_back(std::make_unique<FuseFunction>(
          FuseFunction{.decl = f,
                       .where = absl::StrCat(FileOf(f), ":", NameOf(f)),
                       .stmts = std::move(statements.all)}));
      by_decl_[f] = functions_.back().get();
      if (f->isExternallyVisible()) {
        extern_[f->getName().str()] = functions_.back().get();
      }
    }
  }
}

std::string FuseProgram::FileOf(const clang::Decl *absl_nonnull d) const {
  const clang::SourceManager &sm = d->getASTContext().getSourceManager();
  clang::PresumedLoc at = sm.getPresumedLoc(d->getLocation());
  if (at.isInvalid()) {
    return "";  // one that Clang makes itself, as __va_list_tag
  }
  std::string_view file = at.getFilename();
  absl::ConsumePrefix(&file, root_);
  return std::string(file);
}

const FuseFunction *absl_nullable FuseProgram::Ours(
    const clang::FunctionDecl *absl_nullable f) const {
  if (f == nullptr) {
    return nullptr;
  }
  if (auto it = by_decl_.find(f->getDefinition()); it != by_decl_.end()) {
    return it->second;
  }
  auto it = extern_.find(f->getName().str());
  return it == extern_.end() ? nullptr : it->second;
}

const KernelFunction *absl_nullable FuseProgram::RowOf(
    const clang::FunctionDecl &f) const {
  if (const KernelFunction *row = WrittenRowOf(f)) {
    return row;
  }
  if (!IsToRead(f)) {
    return nullptr;
  }
  if (auto it = read_.find(&f); it != read_.end()) {
    return it->second.get();
  }
  BodyUse use = bodies_.Of(f);
  if (MadeIn(f) != nullptr) {
    use = {.is_known = true, .does = Handling::kMakes};
  }
  if (!use.is_known || use.returns) {
    return nullptr;
  }
  std::unique_ptr<KernelFunction> &row = read_[&f];
  row = std::make_unique<KernelFunction>(
      KernelFunction{.name = NameOf(&f),
                     .header = "",
                     .type = "",
                     .does = use.does,
                     .clause = "its body says so"});
  return row.get();
}

// One that somebody wrote of another function of that name is no body to read,
// nor is one of fs/fuse.
bool FuseProgram::IsToRead(const clang::FunctionDecl &f) const {
  return known_.has_value() && Ours(&f) == nullptr &&
         absl::c_none_of(*known_, [&](const KernelFunction &row) {
           return row.name == NameOf(&f);
         });
}

const clang::CallExpr *absl_nullable FuseProgram::MadeIn(
    const clang::FunctionDecl &f) const {
  const clang::FunctionDecl *body = nullptr;
  if (!IsToRead(f) || !f.hasBody(body)) {
    return nullptr;
  }
  const auto *all = llvm::cast<clang::CompoundStmt>(body->getBody());
  const auto *returned =
      all->size() == 1 ? llvm::dyn_cast<clang::ReturnStmt>(all->body_front())
                       : nullptr;
  const clang::FunctionDecl *callee =
      returned == nullptr ? nullptr : CalleeOf(returned->getRetValue());
  const KernelFunction *row =
      callee == nullptr ? nullptr : WrittenRowOf(*callee);
  return row != nullptr && row->does == Handling::kMakes
             ? llvm::cast<clang::CallExpr>(returned->getRetValue())
             : nullptr;
}

bool FuseProgram::OnlyReads(const clang::FunctionDecl &f) const {
  if (!IsToRead(f)) {
    return false;
  }
  BodyUse use = bodies_.Of(f);
  return use.is_known && use.does == Handling::kReads;
}

std::optional<CallsBack> FuseProgram::CallsBackOf(
    const clang::FunctionDecl &f) const {
  return bodies_.Of(f).calls_back;
}

std::string FuseProgram::WhyNoRow(const clang::FunctionDecl &f) const {
  BodyUse use = bodies_.Of(f);
  return use.is_known ? "it returns an address" : use.why_not;
}

const KernelFunction *absl_nullable FuseProgram::WrittenRowOf(
    const clang::FunctionDecl &f) const {
  if (!known_.has_value()) {
    return nullptr;
  }
  for (const KernelFunction &row : *known_) {
    if (IsDeclaredAs(f, row)) {
      return &row;
    }
  }
  return nullptr;
}

bool FuseProgram::IsDeclaredAs(const clang::FunctionDecl &f,
                               const KernelFunction &row) const {
  return row.name == NameOf(&f) &&
         absl::c_all_of(f.redecls(),
                        [&](const clang::FunctionDecl *absl_nonnull d) {
                          return FileOf(d) == row.header &&
                                 d->getType().getAsString() == row.type;
                        });
}

bool FuseProgram::IsImpostor(const clang::FunctionDecl &f) const {
  return known_.has_value() && WrittenRowOf(f) == nullptr &&
         absl::c_any_of(*known_, [&](const KernelFunction &row) {
           return row.name == NameOf(&f) &&
                  !row.header.starts_with("fs/fuse/");
         });
}

absl::flat_hash_set<const FuseFunction *> FuseProgram::LedToBy(
    const FuseFunction &f) const {
  absl::flat_hash_set<const FuseFunction *> led = {&f};
  std::vector<const FuseFunction *> work = {&f};
  while (!work.empty()) {
    const FuseFunction &one = *work.back();
    work.pop_back();
    for (const clang::Stmt *s : one.stmts) {
      const FuseFunction *ours = Ours(CalleeOf(s));
      if (ours != nullptr && led.insert(ours).second) {
        work.push_back(ours);
      }
    }
  }
  return led;
}

}  // namespace dcfs

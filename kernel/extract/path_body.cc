// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/path_body.h"

#include <climits>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/program.h"
#include "llvm/ADT/SCCIterator.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::Expr;
using clang::Stmt;
using clang::VarDecl;

// The place of the first bit of a struct's first byte, past the end of any.
constexpr int64_t kBitPlaces = int64_t{1} << 40;

using Variables = absl::flat_hash_set<const VarDecl *>;

// The local scalar that `e` names; null when it names none.
const VarDecl *absl_nullable ScalarOf(const Expr *absl_nonnull e) {
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(e->IgnoreParens());
  const auto *var =
      ref == nullptr ? nullptr : llvm::dyn_cast<VarDecl>(ref->getDecl());
  return var != nullptr && var->hasLocalStorage() &&
                 var->getType()->isScalarType()
             ? var
             : nullptr;
}

// `x = y`, when `s` is one.
const clang::BinaryOperator *absl_nullable AssignmentIn(
    const Stmt *absl_nonnull s) {
  const auto *binary = llvm::dyn_cast<clang::BinaryOperator>(s);
  return binary != nullptr && binary->getOpcode() == clang::BO_Assign ? binary
                                                                      : nullptr;
}

// How the statements of a function name its variables.
struct Named {
  Variables always = {};                         // the address is taken
  absl::flat_hash_set<const Expr *> given = {};  // `x` of `x = 1`
};

Named NamedIn(const std::vector<const Stmt *> &statements) {
  Named named;
  for (const Stmt *s : statements) {
    const auto *e = llvm::dyn_cast<Expr>(s);
    if (const Expr *to = e == nullptr ? nullptr : AddressedBy(e)) {
      named.always.insert(ScalarOf(to));
    }
    if (const clang::BinaryOperator *assign = AssignmentIn(s)) {
      named.given.insert(assign->getLHS()->IgnoreParens());
    }
    if (!llvm::isa<clang::AsmStmt>(s)) {
      continue;
    }
    for (const Stmt *child : s->children()) {
      if (const auto *operand = llvm::dyn_cast_or_null<Expr>(child)) {
        named.always.insert(ScalarOf(operand));
      }
    }
  }
  return named;
}

// `live` before `s`, where it is `live` after it.
void PassBack(const Stmt *absl_nonnull s, const Named &named, Variables &live) {
  if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(s)) {
    for (const clang::Decl *d : decls->decls()) {
      live.erase(llvm::dyn_cast<VarDecl>(d));
    }
  } else if (const clang::BinaryOperator *assign = AssignmentIn(s)) {
    live.erase(ScalarOf(assign->getLHS()));
  } else if (const auto *e = llvm::dyn_cast<Expr>(s);
             e != nullptr && !named.given.contains(e)) {
    live.insert(ScalarOf(e));
  }
}

// The variables that may still be used at the start of `block`, by what is
// known of those that follow it.
Variables LiveBefore(const clang::CFGBlock &block, const PathBody &body,
                     const Named &named) {
  Variables live = named.always;
  for (const clang::CFGBlock::AdjacentBlock &next : block.succs()) {
    auto known = body.live.find(next.getReachableBlock());
    if (known != body.live.end()) {
      live.insert(known->second.begin(), known->second.end());
    }
  }
  for (const clang::CFGElement &element : llvm::reverse(block)) {
    if (auto stmt = element.getAs<clang::CFGStmt>()) {
      PassBack(stmt->getStmt(), named, live);
    }
  }
  live.insert(named.always.begin(), named.always.end());
  return live;
}

void FindLive(PathBody &body, const std::vector<const Stmt *> &statements) {
  Named named = NamedIn(statements);
  for (bool more = true; more;) {
    more = false;
    for (const clang::CFGBlock *block : *body.cfg) {
      Variables live = LiveBefore(*block, body, named);
      auto [known, is_new] = body.live.try_emplace(block);
      if (is_new || live != known->second) {
        known->second = std::move(live);
        more = true;
      }
    }
  }
}

// What `s` uses the value of.
void Use(const Stmt *absl_nonnull s, PathBody &body) {
  auto use = [&](const Stmt *absl_nullable child) {
    if (const auto *e = llvm::dyn_cast_or_null<Expr>(child)) {
      body.used.insert(e->IgnoreParens());
    }
  };
  if (const auto *block = llvm::dyn_cast<clang::StmtExpr>(s)) {
    use(LastOf(block));
  } else if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(s)) {
    for (const clang::Decl *d : decls->decls()) {
      const auto *var = llvm::dyn_cast<VarDecl>(d);
      use(var == nullptr ? nullptr : var->getInit());
    }
  } else if (llvm::isa<Expr, clang::ReturnStmt, clang::AsmStmt>(s)) {
    for (const Stmt *child : s->children()) {
      use(child);
    }
  }
  if (const auto *either = llvm::dyn_cast<clang::ConditionalOperator>(s)) {
    body.arms.insert(either->getTrueExpr()->IgnoreParens());
    body.arms.insert(either->getFalseExpr()->IgnoreParens());
  }
  if (const auto *both = llvm::dyn_cast<clang::BinaryOperator>(s);
      both != nullptr && both->isLogicalOp()) {
    body.arms.insert(both->getRHS()->IgnoreParens());
  }
}

}  // namespace

absl_nonnull std::unique_ptr<PathBody> PathBodyOf(
    const clang::FunctionDecl *absl_nonnull f) {
  auto body = std::make_unique<PathBody>();
  clang::CFG::BuildOptions build;
  build.AddImplicitDtors = true;
  build.setAllAlwaysAdd();
  body->cfg = clang::CFG::buildCFG(f, f->getBody(), &f->getASTContext(), build);
  Statements statements;
  statements.TraverseDecl(f);
  for (const Stmt *s : statements.all) {
    Use(s, *body);
  }
  if (body->cfg != nullptr) {
    for (const clang::CFGBlock *block : *body->cfg) {
      if (const auto *condition =
              llvm::dyn_cast_or_null<Expr>(block->getLastCondition())) {
        body->used.insert(condition->IgnoreParens());
      }
    }
    FindLive(*body, statements.all);
    for (auto part = llvm::scc_begin(body->cfg.get()); !part.isAtEnd();
         ++part) {
      if (part.hasCycle()) {
        body->in_loops.insert(part->begin(), part->end());
      }
    }
  }
  return body;
}

const Expr *absl_nullable LastOf(const clang::StmtExpr *absl_nonnull e) {
  const clang::CompoundStmt *block = e->getSubStmt();
  // It may have a label.
  const auto *last = block->body_empty()
                         ? nullptr
                         : llvm::dyn_cast<clang::ValueStmt>(block->body_back());
  return last == nullptr ? nullptr : last->getExprStmt();
}

const clang::MemberExpr *absl_nullable MemberOf(const Expr *absl_nonnull e) {
  return llvm::dyn_cast<clang::MemberExpr>(e->IgnoreParenImpCasts());
}

const Expr *absl_nullable AddressedBy(const Expr *absl_nonnull e) {
  const auto *unary =
      llvm::dyn_cast<clang::UnaryOperator>(e->IgnoreParenImpCasts());
  return unary != nullptr && unary->getOpcode() == clang::UO_AddrOf
             ? unary->getSubExpr()
             : nullptr;
}

std::optional<int64_t> ConstantOf(const Expr *absl_nonnull e,
                                  const clang::ASTContext &context) {
  Expr::EvalResult result;
  if (!e->getType()->isIntegralOrEnumerationType() ||
      !e->EvaluateAsInt(result, context)) {
    return std::nullopt;
  }
  // Nothing for one that is too much for it.
  return result.Val.getInt().tryExtValue();
}

int64_t SizeOf(clang::QualType type, const clang::ASTContext &context) {
  return type->isFunctionType() || type->isIncompleteType()
             ? 1
             : context.getTypeSizeInChars(type).getQuantity();
}

int64_t OffsetOf(const clang::FieldDecl *absl_nonnull field) {
  const clang::ASTContext &context = field->getASTContext();
  return context
      .toCharUnitsFromBits(static_cast<int64_t>(context.getFieldOffset(field)))
      .getQuantity();
}

int64_t PlaceOfBit(int64_t at, int64_t number) {
  return at + (number / CHAR_BIT) + (((number % CHAR_BIT) + 1) * kBitPlaces);
}

int64_t PlaceOf(const clang::FieldDecl *absl_nonnull field) {
  int64_t place = OffsetOf(field);
  if (field->isBitField()) {
    auto bits =
        static_cast<int64_t>(field->getASTContext().getFieldOffset(field) %
                             field->getASTContext().getCharWidth());
    place += (bits + 1) * kBitPlaces;
  }
  return place;
}

const clang::FieldDecl *absl_nullable FieldNamed(
    const clang::RecordDecl *absl_nullable record, std::string_view name) {
  if (record == nullptr || record->getDefinition() == nullptr) {
    return nullptr;
  }
  auto fields = record->getDefinition()->fields();
  auto it =
      absl::c_find_if(fields, [&](const clang::FieldDecl *absl_nonnull f) {
        return std::string_view(f->getName()) == name;
      });
  return it == fields.end() ? nullptr : *it;
}

std::string NameOfField(const clang::FieldDecl *absl_nonnull field) {
  return absl::StrCat(OwnerOf(field), ".", field->getName().str());
}

std::string NameOfLvalue(const Expr *absl_nonnull lvalue) {
  const clang::MemberExpr *member = MemberOf(lvalue);
  return member == nullptr ? "" : NameOfField(FieldOf(member));
}

PathRange RangeOf(int64_t place, int64_t bits) {
  // A byte may be before the start.
  int64_t bit = (place + (kBitPlaces / 2)) / kBitPlaces;
  int64_t from = (place - (bit * kBitPlaces)) * CHAR_BIT;
  from += bit == 0 ? 0 : bit - 1;
  return {.from = from, .to = from + bits};
}

int64_t WidthOf(const clang::FieldDecl *absl_nonnull field) {
  return field->isBitField()
             ? int64_t{field->getBitWidthValue()}
             : SizeOf(field->getType(), field->getASTContext()) * CHAR_BIT;
}

int64_t WidthOf(const Expr *absl_nonnull lvalue,
                const clang::ASTContext &context) {
  const clang::MemberExpr *member = MemberOf(lvalue);
  return member == nullptr ? SizeOf(lvalue->getType(), context) * CHAR_BIT
                           : WidthOf(FieldOf(member));
}

}  // namespace dcfs

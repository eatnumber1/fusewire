// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/claims.h"

#include <cstddef>
#include <cstdint>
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
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/PrettyPrinter.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/SourceLocation.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/Token.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/iterator_range.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::Expr;
using clang::SourceLocation;
using clang::SourceManager;
using clang::Stmt;
using clang::VarDecl;

std::vector<const Stmt *> PartsOf(const Stmt &s) {
  Statements parts;
  parts.TraverseStmt(const_cast<Stmt *>(&s));
  return std::move(parts.all);
}

// Whether `s` is `do { ... } while (0)`, which a macro is written as.
bool IsOnce(const Stmt &s, const ASTContext &context) {
  const auto *loop = llvm::dyn_cast<clang::DoStmt>(&s);
  Expr::EvalResult again;
  return loop != nullptr && loop->getCond()->EvaluateAsInt(again, context) &&
         again.Val.getInt().isZero();
}

bool IsLoop(const Stmt &s, const ASTContext &context) {
  return llvm::isa<clang::ForStmt, clang::WhileStmt, clang::DoStmt>(s) &&
         !IsOnce(s, context);
}

// What running some code does but give a value.
struct Effects {
  // What else than a change of a variable it may do; empty for nothing.
  std::string why = {};
  absl::flat_hash_set<const VarDecl *> assigned = {};
  // Whether it reads what another may change at any time, by READ_ONCE.
  bool is_volatile = false;
};

// What `s` itself assigns to; null for nothing.
const Expr *absl_nullable ChangedBy(const Stmt &s) {
  if (const auto *both = llvm::dyn_cast<clang::BinaryOperator>(&s);
      both != nullptr && both->isAssignmentOp()) {
    return both->getLHS();
  }
  const auto *step = llvm::dyn_cast<clang::UnaryOperator>(&s);
  return step != nullptr && step->isIncrementDecrementOp() ? step->getSubExpr()
                                                           : nullptr;
}

// Adds what `s` alone does, and not its parts. Adds what it calls to `called`.
void AddEffect(const Stmt &s, const ASTContext &context, Effects &effects,
               std::vector<const clang::FunctionDecl *> &called) {
  if (const Expr *changed = ChangedBy(s)) {
    const VarDecl *var = NamedVariable(changed);
    if (var == nullptr || !var->hasLocalStorage()) {
      effects.why = absl::StrCat("changes ", SourceText(*changed, context));
      return;
    }
    effects.assigned.insert(var);
  }
  if (llvm::isa<clang::AsmStmt, clang::AtomicExpr>(s)) {
    effects.why = "has assembly";
  } else if (IsLoop(s, context)) {
    effects.why = "has a loop";
  }
  if (const auto *cast = llvm::dyn_cast<clang::CastExpr>(&s);
      cast != nullptr && cast->getCastKind() == clang::CK_LValueToRValue) {
    effects.is_volatile |= cast->getSubExpr()->getType().isVolatileQualified();
  }
  const auto *call = llvm::dyn_cast<clang::CallExpr>(&s);
  if (call == nullptr) {
    return;
  }
  const clang::FunctionDecl *callee = call->getDirectCallee();
  if (callee == nullptr) {
    effects.why = "calls by a pointer";
  } else if (const clang::FunctionDecl *body = callee->getDefinition()) {
    called.push_back(body);
  } else if (!callee->hasAttr<clang::ConstAttr>()) {
    effects.why = absl::StrCat("calls ", NameOf(callee));
  }
}

// The parts of `s` but what no run of it comes to: `if (0) ...`, as pr_debug
// has, and the checks that a macro makes when it is compiled.
std::vector<const Stmt *> RunPartsOf(const Stmt &s, const ASTContext &context) {
  std::vector<const Stmt *> parts = PartsOf(s);
  absl::flat_hash_set<const Stmt *> never;
  for (const Stmt *part : parts) {
    const auto *branch = llvm::dyn_cast<clang::IfStmt>(part);
    Expr::EvalResult holds;
    if (branch != nullptr && branch->getCond()->EvaluateAsInt(holds, context) &&
        holds.Val.getInt().isZero()) {
      std::vector<const Stmt *> in = PartsOf(*branch->getThen());
      never.insert(in.begin(), in.end());
    }
  }
  std::erase_if(parts, [&](const Stmt *absl_nonnull part) {
    return never.contains(part);
  });
  return parts;
}

Effects EffectsOf(const Stmt &s, const ASTContext &context) {
  Effects effects;
  std::vector<const clang::FunctionDecl *> called;
  absl::flat_hash_set<const clang::FunctionDecl *> seen;
  for (const Stmt *part : RunPartsOf(s, context)) {
    AddEffect(*part, context, effects, called);
  }
  // `called` grows.
  for (size_t i = 0; i < called.size() && effects.why.empty(); ++i) {
    if (!seen.insert(called[i]).second) {
      continue;
    }
    Effects theirs;
    for (const Stmt *part : RunPartsOf(*called[i]->getBody(), context)) {
      AddEffect(*part, context, theirs, called);
    }
    effects.is_volatile |= theirs.is_volatile;
    if (!theirs.why.empty()) {
      effects.why =
          absl::StrCat("calls ", NameOf(called[i]), ", which ", theirs.why);
    }
  }
  return effects;
}

bool MayLeave(const Stmt &s) {
  return absl::c_any_of(PartsOf(s), [](const Stmt *absl_nonnull part) {
    return llvm::isa<clang::ReturnStmt, clang::GotoStmt>(part);
  });
}

// Whether nothing after `s` is run because it was.
bool Leaves(const Stmt &s) {
  const Stmt *last = &s;
  while (const auto *block =
             llvm::dyn_cast_or_null<clang::CompoundStmt>(last)) {
    last = block->body_empty() ? nullptr : block->body_back();
  }
  return llvm::isa_and_nonnull<clang::ReturnStmt, clang::GotoStmt>(last);
}

// A type, for a cast to it: no name that is known in the function alone.
absl::StatusOr<std::string> TypeText(clang::QualType type,
                                     const ASTContext &context) {
  std::string text = type.getCanonicalType().getAsString(
      clang::PrintingPolicy(context.getLangOpts()));
  if (absl::StrContains(text, "(unnamed")) {
    return FailedPreconditionErrorBuilder() << "a type has no name";
  }
  return text;
}

// What `status` says, for a line of the list: without the lines of this tool it
// came by.
std::string_view StatusToString(const absl::Status &status) {
  return status.message();
}

// Those of `parts` that have their size asked alone: they have no value.
absl::flat_hash_set<const Stmt *> SizedIn(
    const std::vector<const Stmt *> &parts) {
  absl::flat_hash_set<const Stmt *> sized;
  for (const Stmt *s : parts) {
    if (const auto *size = llvm::dyn_cast<clang::UnaryExprOrTypeTraitExpr>(s);
        size != nullptr && !size->isArgumentType()) {
      std::vector<const Stmt *> in = PartsOf(*size->getArgumentExpr());
      sized.insert(in.begin(), in.end());
    }
  }
  return sized;
}

// What the code of a function says before some place in it, by the values of
// its parameters when it is called. It fails on what it can't say so.
class AtEntry {
 public:
  explicit AtEntry(const FuseFunction &f)
      : f_(f),
        context_(f.decl->getASTContext()),
        sm_(context_.getSourceManager()) {
    for (const clang::ParmVarDecl *one : f.decl->parameters()) {
      values_.emplace(one, absl::StrCat("my_", one->getNameAsString()));
    }
  }

  // Goes from the start of the function to `target`, a statement of it.
  absl::Status GoTo(const Stmt &target);
  // What has to hold for a path to come there, and the part of it that who
  // calls the function has to see to.
  const std::vector<std::string> &premises() const { return premises_; }
  const std::vector<std::string> &given() const { return given_; }

  // `e` where the path is.
  absl::StatusOr<std::string> TextOf(const Expr &e) const;

 private:
  // What is written where, by SourceLocation::getRawEncoding.
  using Names = absl::flat_hash_map<unsigned, std::string>;
  // What a path may go past, and the `under_` of it.
  struct Step {
    const Stmt *absl_nonnull s;
    std::string under;
  };

  absl::StatusOr<Names> NamesIn(const Expr &e) const;
  absl::Status Pass(const Stmt &s);
  absl::StatusOr<std::vector<Step>> PassOne(const Stmt &s);
  absl::StatusOr<std::vector<Step>> PassIf(const Stmt &s);
  absl::Status Declare(const VarDecl &var);
  // Goes past `s`, which does not leave, and may change variables alone.
  absl::Status Run(const Stmt &s);
  absl::Status Stop(const Stmt &s);
  // That `text` does not hold where the path is, or it would have left.
  void LeftBy(std::string_view text) {
    premises_.push_back(under_.empty()
                            ? absl::StrCat("!(", text, ")")
                            : absl::StrCat("!(", under_, "(", text, "))"));
  }

  const FuseFunction &f_;
  const ASTContext &context_;
  const SourceManager &sm_;
  // What each variable is, or why that is not known.
  absl::flat_hash_map<const VarDecl *, absl::StatusOr<std::string>> values_;
  std::vector<std::string> premises_;
  std::vector<std::string> given_;
  std::string under_;  // `(X) && ` within an `if` that it may go past
};

// What each name of a variable of the function in `e` stands for, where it is
// written.
absl::StatusOr<AtEntry::Names> AtEntry::NamesIn(const Expr &e) const {
  std::vector<const Stmt *> parts = PartsOf(e);
  absl::flat_hash_set<const Stmt *> sized = SizedIn(parts);
  Names names;
  for (const Stmt *s : parts) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    const auto *var =
        ref == nullptr ? nullptr : llvm::dyn_cast<VarDecl>(ref->getDecl());
    auto value = values_.find(var);
    if (value == values_.end()) {
      continue;
    }
    std::string text;
    if (sized.contains(ref) && !llvm::isa<clang::ParmVarDecl>(var)) {
      ASSIGN_OR_RETURN(
          std::string type,
          TypeText(context_.getPointerType(var->getType()), context_));
      text = absl::StrCat("(*(", type, ")0)");
    } else {
      ASSIGN_OR_RETURN(text, value->second);
    }
    SourceLocation at = ref->getLocation();
    while (sm_.isMacroArgExpansion(at)) {
      at = sm_.getImmediateSpellingLoc(at);
    }
    if (at.isMacroID()) {
      return FailedPreconditionErrorBuilder()
             << "a macro names `" << var->getNameAsString() << "`";
    }
    names.emplace(at.getRawEncoding(), std::move(text));
  }
  return names;
}

absl::StatusOr<std::string> AtEntry::TextOf(const Expr &e) const {
  Effects effects = EffectsOf(e, context_);
  // One of a statement expression in `e` is its own.
  bool is_changed = absl::c_any_of(
      effects.assigned,
      [&](const VarDecl *absl_nonnull var) { return values_.contains(var); });
  if (MayLeave(e)) {
    effects.why = "may leave";
  } else if (effects.why.empty() && is_changed) {
    effects.why = "changes a variable";
  } else if (effects.is_volatile && effects.why.empty()) {
    effects.why = "is read by READ_ONCE, and may be another for the function";
  }
  if (!effects.why.empty()) {
    return FailedPreconditionErrorBuilder()
           << "`" << SourceText(e, context_) << "` " << effects.why;
  }
  clang::CharSourceRange range = clang::Lexer::makeFileCharRange(
      clang::CharSourceRange::getTokenRange(e.getSourceRange()), sm_,
      context_.getLangOpts());
  if (range.isInvalid()) {
    return FailedPreconditionErrorBuilder()
           << "`" << SourceText(e, context_) << "` is a part of a macro's";
  }
  Names names;
  ASSIGN_OR_RETURN(names, NamesIn(e));
  auto [file, begin] = sm_.getDecomposedLoc(range.getBegin());
  clang::Lexer lexer(file, sm_.getBufferOrFake(file), sm_,
                     context_.getLangOpts());
  lexer.seek(begin, false);
  std::string text;
  clang::Token token = {};
  for (lexer.LexFromRawLexer(token); token.getLocation() < range.getEnd();
       lexer.LexFromRawLexer(token)) {
    bool is_spaced = token.hasLeadingSpace() || token.isAtStartOfLine();
    std::string spelled =
        clang::Lexer::getSpelling(token, sm_, context_.getLangOpts());
    auto name = names.find(token.getLocation().getRawEncoding());
    absl::StrAppend(&text, is_spaced ? " " : "",
                    name == names.end() ? spelled : name->second);
  }
  return text;
}

absl::Status AtEntry::Run(const Stmt &s) {
  Effects effects = EffectsOf(s, context_);
  if (!effects.why.empty()) {
    return FailedPreconditionErrorBuilder()
           << "before it, `" << SourceText(s, context_) << "` " << effects.why;
  }
  for (const VarDecl *var : effects.assigned) {
    values_.insert_or_assign(var, FailedPreconditionErrorBuilder()
                                      << "`" << var->getNameAsString()
                                      << "` is changed before it");
  }
  return absl::OkStatus();
}

absl::Status AtEntry::Declare(const VarDecl &var) {
  const Expr *init = var.getInit();
  absl::StatusOr<std::string> value = FailedPreconditionErrorBuilder()
                                      << "`" << var.getNameAsString()
                                      << "` has no value that is known";
  if (init != nullptr && var.getType()->isScalarType()) {
    absl::StatusOr<std::string> type = TypeText(var.getType(), context_);
    absl::StatusOr<std::string> made = TextOf(*init);
    if (!type.ok() || !made.ok()) {
      value = type.ok() ? made.status() : type.status();
    } else {
      value = absl::StrCat("((", *type, ")(", *made, "))");
    }
  }
  if (init != nullptr) {
    RETURN_IF_ERROR(Run(*init));
  }
  values_.insert_or_assign(&var, std::move(value));
  return absl::OkStatus();
}

// Notes what BUG_ON, which `s` is the expansion of, stops the machine for.
absl::Status AtEntry::Stop(const Stmt &s) {
  const clang::IfStmt *asks = nullptr;
  for (const Stmt *part : PartsOf(s)) {
    asks = asks == nullptr ? llvm::dyn_cast<clang::IfStmt>(part) : asks;
  }
  const Expr *e = asks == nullptr ? nullptr : asks->getCond();
  // unlikely(x) is __builtin_expect(!!(x), 0).
  while (e != nullptr) {
    e = e->IgnoreParenImpCasts();
    if (sm_.isMacroArgExpansion(e->getBeginLoc())) {
      break;
    }
    if (const auto *no = llvm::dyn_cast<clang::UnaryOperator>(e)) {
      e = no->getSubExpr();
      continue;
    }
    const auto *call = llvm::dyn_cast<clang::CallExpr>(e);
    e = call == nullptr ? nullptr : call->getArg(0);
  }
  if (e == nullptr) {
    return FailedPreconditionErrorBuilder() << "a BUG_ON is not read";
  }
  ASSIGN_OR_RETURN(std::string text, TextOf(*e));
  LeftBy(text);
  given_.push_back(premises_.back());
  return absl::OkStatus();
}

// Goes past `s`, which may leave, but for the parts that it gives, which are to
// go past in their order. The path that goes on did not leave.
absl::StatusOr<std::vector<AtEntry::Step>> AtEntry::PassIf(const Stmt &s) {
  const auto *branch = llvm::dyn_cast<clang::IfStmt>(&s);
  if (branch == nullptr) {
    return FailedPreconditionErrorBuilder()
           << "before it, `" << SourceText(s, context_) << "` may leave";
  }
  ASSIGN_OR_RETURN(std::string text, TextOf(*branch->getCond()));
  std::vector<Step> parts;
  for (bool holds : {true, false}) {
    const Stmt *side = holds ? branch->getThen() : branch->getElse();
    std::string is = absl::StrCat(holds ? "(" : "!(", text, ")");
    if (side != nullptr && Leaves(*side)) {
      LeftBy(holds ? text : is);
    } else if (side != nullptr) {
      parts.push_back({.s = side, .under = absl::StrCat(under_, is, " && ")});
    }
  }
  return parts;
}

// The same of any `s`.
absl::StatusOr<std::vector<AtEntry::Step>> AtEntry::PassOne(const Stmt &s) {
  std::vector<Step> parts;
  if (const auto *block = llvm::dyn_cast<clang::CompoundStmt>(&s)) {
    for (const Stmt *one : block->body()) {
      parts.push_back({.s = one, .under = under_});
    }
    return parts;
  }
  if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(&s)) {
    for (const clang::Decl *one : declared->decls()) {
      if (const auto *var = llvm::dyn_cast<VarDecl>(one)) {
        RETURN_IF_ERROR(Declare(*var));
      }
    }
    return parts;
  }
  if (MacroAround(s, context_) == "BUG_ON") {
    RETURN_IF_ERROR(Stop(s));
    return parts;
  }
  if (MayLeave(s)) {
    return PassIf(s);
  }
  RETURN_IF_ERROR(Run(s));
  return parts;
}

// Goes past `s`, which a path runs before it comes to where it goes.
absl::Status AtEntry::Pass(const Stmt &s) {
  std::vector<Step> left = {{.s = &s, .under = ""}};  // the next one last
  while (!left.empty()) {
    Step step = std::move(left.back());
    left.pop_back();
    under_ = std::move(step.under);
    ASSIGN_OR_RETURN(std::vector<Step> parts, PassOne(*step.s));
    absl::c_reverse(parts);
    absl::c_move(parts, std::back_inserter(left));
  }
  under_.clear();
  return absl::OkStatus();
}

absl::Status AtEntry::GoTo(const Stmt &target) {
  auto has = [&](const Stmt *absl_nonnull s) {
    return absl::c_contains(PartsOf(*s), &target);
  };
  const Stmt *at = f_.decl->getBody();
  while (at != &target) {
    if (const auto *block = llvm::dyn_cast<clang::CompoundStmt>(at)) {
      const auto *next = llvm::find_if(block->body(), has);
      for (const Stmt *s : llvm::make_range(block->body_begin(), next)) {
        RETURN_IF_ERROR(Pass(*s));
      }
      at = *next;
      continue;
    }
    const auto *branch = llvm::dyn_cast<clang::IfStmt>(at);
    if (branch == nullptr || has(branch->getCond())) {
      return FailedPreconditionErrorBuilder()
             << "it is in a " << at->getStmtClassName();
    }
    ASSIGN_OR_RETURN(std::string text, TextOf(*branch->getCond()));
    bool holds = has(branch->getThen());
    premises_.push_back(holds ? absl::StrCat("(", text, ")")
                              : absl::StrCat("!(", text, ")"));
    at = holds ? branch->getThen() : branch->getElse();
  }
  return absl::OkStatus();
}

// The claims of one row of a function.
class RowClaims {
 public:
  RowClaims(const FuseFunction &f, size_t n, const FuseProgram &program,
            std::string_view root, Claims &claims)
      : f_(f), n_(n), program_(program), root_(root), at_(f), claims_(claims) {}

  void Add(const clang::Stmt &branch, const Paths &paths);
  void AddPredicate(const clang::ReturnStmt &end, const Expr &value);

 private:
  // The sides of an `if`.
  struct Sides {
    Outcome then;
    Outcome otherwise;
  };
  // Adds the claim of the side where `condition` holds, or does not.
  void AddSide(const Sides &sides, bool holds,
               const absl::StatusOr<std::string> &condition);
  std::string Code(std::string_view name, std::string_view condition,
                   std::string_view answer, bool is) const;
  void Claim(std::string_view side, std::string_view condition,
             std::string_view answer, std::string_view turned);
  void Refuse(std::string_view side, std::string_view why) {
    claims_.list.push_back(
        absl::StrCat("no claim ", f_.where, "#", n_, " ", side, " | ", why));
  }

  const FuseFunction &f_;
  size_t n_;
  const FuseProgram &program_;
  std::string_view root_;
  AtEntry at_;
  Claims &claims_;
};

// `bool NAME(...)` that says that what the function returns, `got`, `is` such
// that `answer` holds, or is not, where the premises and `condition` do.
std::string RowClaims::Code(std::string_view name, std::string_view condition,
                            std::string_view answer, bool is) const {
  const ASTContext &context = f_.decl->getASTContext();
  std::vector<std::string> parameters;
  std::vector<std::string> arguments;
  for (const clang::ParmVarDecl *one : f_.decl->parameters()) {
    std::string mine = absl::StrCat("my_", one->getNameAsString());
    clang::QualType type = one->getType().getCanonicalType();
    std::string declared = mine;
    type.getAsStringInternal(declared,
                             clang::PrintingPolicy(context.getLangOpts()));
    parameters.push_back(std::move(declared));
    arguments.push_back(std::move(mine));
  }
  std::vector<std::string> all = at_.premises();
  if (!condition.empty()) {
    all.emplace_back(condition);
  }
  std::string head = absl::StrCat(
      "bool ", name, "(",
      parameters.empty() ? "void" : absl::StrJoin(parameters, ", "), ")");
  return absl::StrCat(
      head, "; ", head, " { return ",
      all.empty() ? ""
                  : absl::StrCat("!(", absl::StrJoin(all, " && "), ") || "),
      is ? "" : "!", "({ long got = (long)", NameOf(f_.decl), "(",
      absl::StrJoin(arguments, ", "), "); ", answer, "; }); }");
}

// Adds the claim that what the function returns is as `answer` says where
// `condition` holds, and the wrong ones: that it is not, and that it is where
// `turned` holds.
void RowClaims::Claim(std::string_view side, std::string_view condition,
                      std::string_view answer, std::string_view turned) {
  const ASTContext &context = f_.decl->getASTContext();
  const SourceManager &sm = context.getSourceManager();
  std::string_view source =
      sm.getFileEntryRefForID(sm.getMainFileID())->getName();
  absl::ConsumePrefix(&source, root_);
  absl::ConsumePrefix(&source, "/");
  absl::btree_set<std::string> loops;
  for (const FuseFunction *led : program_.LedToBy(f_)) {
    if (absl::c_any_of(led->stmts, [&](const Stmt *absl_nonnull s) {
          return IsLoop(*s, context);
        })) {
      loops.emplace(NameOf(led->decl));
    }
  }
  auto [file, is_new] = claims_.files.try_emplace(std::string(source));
  if (is_new) {
    file->second =
        absl::StrCat("// SPDX-License-Identifier: GPL-2.0-only\n#include \"",
                     source.substr(source.rfind('/') + 1), "\"\n");
  }
  std::string name = absl::StrCat(NameOf(f_.decl), "_", n_, "_", side);
  auto add = [&](std::string_view kind, std::string_view end,
                 std::string_view where, bool is) {
    std::string one = absl::StrCat(name, end);
    absl::StrAppend(&file->second, Code(one, where, answer, is), "\n");
    claims_.list.push_back(absl::StrCat(kind, " ", source, " ", one));
  };
  add("claim", "", condition, /*is=*/true);
  absl::StrAppend(
      &claims_.list.back(), " | given ",
      at_.given().empty() ? "nothing" : absl::StrJoin(at_.given(), ", "),
      " | loops ", loops.empty() ? "none" : absl::StrJoin(loops, ", "));
  add("wrong", "_answer", condition, /*is=*/false);
  if (!turned.empty()) {
    add("wrong", "_turned", turned, /*is=*/true);
  }
}

// Whether `f` returns one of the numbers of a side, `ends`, on the other too.
bool IsWhatever(const Outcome &ends, const Outcome &others,
                const clang::FunctionDecl &f) {
  absl::btree_set<int64_t> all = others.returns;
  if (f.getReturnType()->isBooleanType()) {
    all = {0, 1};
  } else if (others.goes_on) {
    return false;
  }
  return absl::c_includes(ends.returns, all);
}

void RowClaims::AddSide(const Sides &sides, bool holds,
                        const absl::StatusOr<std::string> &condition) {
  std::string_view side = holds ? "then" : "else";
  const Outcome &ends = holds ? sides.then : sides.otherwise;
  if (ends.goes_on) {
    return;
  }
  if (IsWhatever(ends, holds ? sides.otherwise : sides.then, *f_.decl)) {
    Refuse(side, "the other side returns nothing else");
    return;
  }
  if (!condition.ok()) {
    Refuse(side, StatusToString(condition.status()));
    return;
  }
  std::string answer = absl::StrJoin(
      ends.returns, " || ", [](std::string *absl_nonnull out, int64_t n) {
        absl::StrAppend(out, "got == ", n);
      });
  std::string is = absl::StrCat("(", *condition, ")");
  std::string is_not = absl::StrCat("!", is);
  Claim(side, holds ? is : is_not, answer, holds ? is_not : is);
  for (const Marks *marks : {&ends.marks, &ends.may}) {
    for (const Mark &mark : *marks) {
      Refuse(side, absl::StrCat("only what it returns is claimed, and not ",
                                "that ", mark.Text(marks == &ends.may)));
    }
  }
}

void RowClaims::Add(const clang::Stmt &branch, const Paths &paths) {
  const auto *asks = llvm::dyn_cast<clang::IfStmt>(&branch);
  if (asks == nullptr) {
    Refuse("any", absl::StrCat("it is a ", branch.getStmtClassName()));
    return;
  }
  absl::Status there = at_.GoTo(branch);
  absl::StatusOr<std::string> condition =
      there.ok() ? at_.TextOf(*asks->getCond()) : there;
  // A path goes each way, or the condition would be no row.
  Outcome none = {.goes_on = true};
  Sides sides = {.then = paths.After(branch, true).value_or(none),
                 .otherwise = paths.After(branch, false).value_or(none)};
  AddSide(sides, /*holds=*/true, condition);
  AddSide(sides, /*holds=*/false, condition);
}

void RowClaims::AddPredicate(const clang::ReturnStmt &end, const Expr &value) {
  absl::Status there = at_.GoTo(end);
  absl::StatusOr<std::string> text = there.ok() ? at_.TextOf(value) : there;
  if (!text.ok()) {
    Refuse("holds", StatusToString(text.status()));
    return;
  }
  Claim("holds", "", absl::StrCat("got == !!(", *text, ")"), "");
}

}  // namespace

void AddClaims(const FuseFunction &f, size_t n, const clang::Stmt &branch,
               const Paths &paths, const FuseProgram &program,
               std::string_view root, Claims &claims) {
  RowClaims(f, n, program, root, claims).Add(branch, paths);
}

void AddClaimsOfPredicate(const FuseFunction &f, size_t n,
                          const clang::ReturnStmt &end,
                          const clang::Expr &value, const FuseProgram &program,
                          std::string_view root, Claims &claims) {
  RowClaims(f, n, program, root, claims).AddPredicate(end, value);
}

}  // namespace dcfs

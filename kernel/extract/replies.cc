// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/replies.h"

#include <cerrno>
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
#include "absl/container/flat_hash_set.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/claims.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/read_functions.h"
#include "kernel/extract/reply_runner.h"
#include "kernel/extract/said.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::Expr;
using clang::Stmt;

// `returns -EIO`, `returns 0 or 1`, `goes on`; and what else each path does.
std::string TextOf(const Outcome &outcome, const ErrorNames &errors) {
  auto add_number = [&](std::string *absl_nonnull out, int64_t n) {
    absl::StrAppend(out, errors.TextOf(n));
  };
  std::string text =
      outcome.returns.empty()
          ? "goes on"
          : absl::StrCat("returns ",
                         absl::StrJoin(outcome.returns, " or ", add_number),
                         outcome.goes_on ? " or goes on" : "");
  for (const Mark &mark : outcome.marks) {
    absl::StrAppend(&text, ", and ", mark.Text(/*may=*/false));
  }
  for (const Mark &mark : outcome.may) {
    absl::StrAppend(&text, ", and ", mark.Text(/*may=*/true));
  }
  return text;
}

// `outcome` with no constants where a path may do anything.
Outcome Plain(Outcome outcome) {
  if (outcome.goes_on) {
    outcome.returns.clear();
  }
  return outcome;
}

absl::btree_set<int64_t> ErrorsOf(const Outcome &outcome) {
  absl::btree_set<int64_t> errors = outcome.returns;
  absl::erase_if(errors, [](int64_t n) { return n >= 0; });
  return errors;
}

// Whether `one` and `other` are what the sides of a condition that refuses come
// to. Where a path may do anything the constants are said only when that is all
// that tells the sides apart, and then only errors.
bool Differ(Outcome &one, Outcome &other) {
  Outcome plain_one = Plain(one);
  Outcome plain_other = Plain(other);
  if (plain_one != plain_other) {
    one = std::move(plain_one);
    other = std::move(plain_other);
    return true;
  }
  return ErrorsOf(one) != ErrorsOf(other);
}

// The conditions `s` has, but a function's `return`.
const Expr *absl_nullable ConditionOf(const Stmt *absl_nonnull s) {
  if (const auto *branch = llvm::dyn_cast<clang::IfStmt>(s)) {
    return branch->getCond();
  }
  if (const auto *loop = llvm::dyn_cast<clang::WhileStmt>(s)) {
    return loop->getCond();
  }
  if (const auto *loop = llvm::dyn_cast<clang::DoStmt>(s)) {
    return loop->getCond();
  }
  if (const auto *loop = llvm::dyn_cast<clang::ForStmt>(s)) {
    return loop->getCond();
  }
  if (const auto *choice = llvm::dyn_cast<clang::SwitchStmt>(s)) {
    return choice->getCond();
  }
  if (const auto *either =
          llvm::dyn_cast<clang::BinaryConditionalOperator>(s)) {
    return either->getCommon();
  }
  const auto *either = llvm::dyn_cast<clang::ConditionalOperator>(s);
  return either == nullptr ? nullptr : either->getCond();
}

// Whether `e` says that something holds, rather than how much there is.
bool IsTruth(const Expr *absl_nonnull e) {
  const Expr *bare = e->IgnoreParenImpCasts();
  const auto *binary = llvm::dyn_cast<clang::BinaryOperator>(bare);
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(bare);
  return e->getType()->isBooleanType() ||
         (binary != nullptr &&
          (binary->isLogicalOp() || binary->isComparisonOp())) ||
         (unary != nullptr && unary->getOpcode() == clang::UO_LNot);
}

// What `f` returns by `s` when that says whether something holds of what the
// daemon wrote; null for anything else.
const Expr *absl_nullable PredicateOf(const Stmt *absl_nonnull s,
                                      const FuseFunction &f, const Said &said) {
  const auto *end = llvm::dyn_cast<clang::ReturnStmt>(s);
  const Expr *value = end == nullptr ? nullptr : end->getRetValue();
  while (value != nullptr) {
    value = value->IgnoreParenCasts();
    const auto *comma = llvm::dyn_cast<clang::BinaryOperator>(value);
    if (comma == nullptr || comma->getOpcode() != clang::BO_Comma) {
      break;
    }
    value = comma->getRHS();
  }
  return value != nullptr && IsTruth(value) && said.Has(value, f) ? value
                                                                  : nullptr;
}

// A condition of a function on what the daemon wrote, and whether its sides
// come to the same.
struct Condition {
  std::string text = {};
  std::string ends = {};  // ` | then END | else END`; empty for the same
};

// `X` | A: END | B: END | else: END, the ends of a `switch`; empty when they
// are all the same.
std::string EndsOf(const clang::SwitchStmt &choice, const Paths &paths,
                   const ASTContext &context) {
  std::vector<std::pair<Outcome, std::vector<std::string>>> ends;
  for (const Paths::Way &way : paths.AfterEach(choice)) {
    auto same = absl::c_find_if(
        ends, [&](const auto &end) { return end.first == way.outcome; });
    if (same == ends.end()) {
      same = ends.insert(ends.end(), {way.outcome, {}});
    }
    same->second.push_back(
        way.of == nullptr ? "else" : WrittenAs(*way.of->getLHS(), context));
  }
  if (ends.size() < 2) {
    return "";
  }
  std::string text;
  for (const auto &[outcome, cases] : ends) {
    absl::StrAppend(&text, " | ", absl::StrJoin(cases, ", "), ": ",
                    TextOf(outcome, paths.errors()));
  }
  return text;
}

// Whether `f` makes `v` of numbers that the daemon wrote alone, and by no call;
// but the error of its answer is one.
bool IsTheDaemons(const clang::VarDecl *absl_nonnull v, const FuseFunction &f,
                  const Said &said) {
  auto is = [&](const Expr *absl_nonnull made) {
    Statements parts;
    parts.TraverseStmt(const_cast<Expr *>(made));
    return said.Has(made, f) &&
           absl::c_none_of(parts.all, [](const Stmt *absl_nonnull s) {
             const auto *e = llvm::dyn_cast<clang::MemberExpr>(s);
             return llvm::isa<clang::CallExpr>(s) ||
                    (e != nullptr &&
                     NameOfLvalue(e) == "fuse_out_header.error");
           });
  };
  const Expr *begins = v->getInit();
  bool any = begins != nullptr;
  bool all = begins == nullptr || is(begins);
  for (const Stmt *s : f.stmts) {
    const clang::BinaryOperator *assign = AssignmentOf(s);
    if (assign != nullptr && NamedVariable(assign->getLHS()) == v) {
      any = true;
      all = all && is(assign->getRHS());
    }
  }
  return any && all;
}

// Whether `e` of `f` asks only whether a number is an error or none, as
// `if (err)`: it is the caller's of whoever refused, not a rule of its own.
bool AsksForAnError(const Expr *absl_nonnull e, const FuseFunction &f,
                    const Said &said) {
  const Expr *bare = e->IgnoreParenCasts();
  if (const auto *no = llvm::dyn_cast<clang::UnaryOperator>(bare);
      no != nullptr && no->getOpcode() == clang::UO_LNot) {
    bare = no->getSubExpr()->IgnoreParenCasts();
  }
  const auto *less = llvm::dyn_cast<clang::BinaryOperator>(bare);
  Expr::EvalResult than;
  if (less != nullptr && less->getOpcode() == clang::BO_LT &&
      less->getRHS()->EvaluateAsInt(than, f.decl->getASTContext()) &&
      than.Val.getInt().isZero()) {
    bare = less->getLHS()->IgnoreParenCasts();
  }
  // The kernel's errors are below 0.
  const clang::VarDecl *named = NamedVariable(bare);
  return named != nullptr && bare->getType()->isSignedIntegerType() &&
         !IsTheDaemons(named, f, said);
}

// Whether `outcome` is that there was no memory.
bool LacksMemory(const Outcome &outcome) {
  return !outcome.goes_on && outcome.marks.empty() && outcome.may.empty() &&
         outcome.returns == absl::btree_set<int64_t>{-ENOMEM};
}

// Whether `e` is but a pointer, or that there is none.
bool AsksForAPointer(const Expr *absl_nonnull e) {
  const Expr *bare = e->IgnoreParenCasts();
  if (const auto *no = llvm::dyn_cast<clang::UnaryOperator>(bare);
      no != nullptr && no->getOpcode() == clang::UO_LNot) {
    bare = no->getSubExpr()->IgnoreParenCasts();
  }
  return bare->getType()->isPointerType();
}

// What the sides of `s`, an `if` or a `?:`, come to: ` | then END | else END`;
// empty for the same, and for a pointer that there was but no memory for.
std::string SidesOf(const Stmt *absl_nonnull s, const Expr *absl_nonnull asks,
                    const Paths &paths, bool refuses) {
  std::optional<Outcome> then = paths.After(*s, true);
  std::optional<Outcome> otherwise = paths.After(*s, false);
  if (!then.has_value() || !otherwise.has_value() ||
      (AsksForAPointer(asks) &&
       ((LacksMemory(*then) && !otherwise->MayRefuse()) ||
        (LacksMemory(*otherwise) && !then->MayRefuse()))) ||
      (refuses && !then->MayRefuse() && !otherwise->MayRefuse()) ||
      !Differ(*then, *otherwise)) {
    return "";
  }
  return absl::StrCat(" | then ", TextOf(*then, paths.errors()), " | else ",
                      TextOf(*otherwise, paths.errors()));
}

// ` where `X`, not `Y``: the conditions on an answer that decide at once
// whether `branch`, which asks for `asks`, is run; empty for none.
std::string WhereOf(const Stmt *absl_nonnull branch,
                    const Expr *absl_nonnull asks, const FuseFunction &f,
                    Said &said) {
  const ASTContext &context = f.decl->getASTContext();
  absl::btree_set<std::string> around;
  for (const Paths::Side &each : said.Around(branch, asks, f)) {
    if (!AsksForAnError(each.condition, f, said)) {
      around.insert(absl::StrCat(each.holds ? "" : "not ",
                                 WrittenAs(*each.condition, context)));
    }
  }
  return around.empty() ? ""
                        : absl::StrCat(" where ", absl::StrJoin(around, ", "));
}

// What `s` of `f` asks where a condition on what the daemon wrote says that it
// is asked, when a side of it refuses; none for anything else.
std::optional<Condition> ConditionUnder(const Stmt *absl_nonnull s,
                                        const FuseFunction &f, Said &said,
                                        const Paths &paths) {
  const auto *branch = llvm::dyn_cast<clang::IfStmt>(s);
  const ASTContext &context = f.decl->getASTContext();
  if (branch == nullptr || said.Has(branch->getCond(), f) ||
      AsksForAnError(branch->getCond(), f, said)) {
    return std::nullopt;
  }
  std::string ends = SidesOf(s, branch->getCond(), paths, /*refuses=*/true);
  if (ends.empty()) {
    return std::nullopt;
  }
  // What is kept is of another answer than the one that is at hand.
  // A said refusal before this condition is past, and still says that this
  // condition is of the answer at hand: ext_map.c's dax_error after a
  // missing backing.
  bool of_this =
      absl::c_any_of(said.Around(s, branch->getCond(), f, /*past=*/true),
                     [&](const Paths::Side &each) {
                       return !AsksForAnError(each.condition, f, said) &&
                              said.KeptIn(each.condition).empty();
                     });
  if (!of_this) {
    return std::nullopt;
  }
  return Condition{.text = absl::StrCat(WrittenAs(*branch->getCond(), context),
                                        WhereOf(s, branch->getCond(), f, said)),
                   .ends = std::move(ends)};
}

// What `s` of `f` asks of what the daemon wrote; none where it asks nothing.
std::optional<Condition> ConditionAt(const Stmt *absl_nonnull s,
                                     const FuseFunction &f, Said &said,
                                     const Paths &paths) {
  const Expr *condition = ConditionOf(s);
  if (condition == nullptr || !said.Has(condition, f)) {
    return std::nullopt;
  }
  const ASTContext &context = f.decl->getASTContext();
  Condition found = {.text = WrittenAs(*condition, context)};
  if (const auto *choice = llvm::dyn_cast<clang::SwitchStmt>(s)) {
    found.ends = EndsOf(*choice, paths, context);
    return found;
  }
  if (!llvm::isa<clang::IfStmt, clang::ConditionalOperator>(s) ||
      AsksForAnError(condition, f, said)) {
    return found;
  }
  found.ends = SidesOf(s, condition, paths, /*refuses=*/false);
  if (!found.ends.empty()) {
    absl::StrAppend(&found.text, WhereOf(s, condition, f, said));
  }
  return found;
}

// The condition that `s` asks, or that is under it.
std::optional<Condition> ConditionOn(const Stmt *absl_nonnull s,
                                     const FuseFunction &f, Said &said,
                                     const Paths &paths) {
  std::optional<Condition> condition = ConditionAt(s, f, said, paths);
  return condition.has_value() ? std::move(condition)
                               : ConditionUnder(s, f, said, paths);
}

// Whether `s` calls a function of `program` that only says whether something
// holds, whatever its type is.
bool IsPredicate(const Stmt *absl_nonnull s, const FuseProgram &program) {
  const FuseFunction *callee = program.Ours(CalleeOf(s));
  bool any = false;
  bool all = callee != nullptr;
  for (const Stmt *each : all ? callee->stmts : std::vector<const Stmt *>{}) {
    if (const auto *end = llvm::dyn_cast<clang::ReturnStmt>(each)) {
      any = true;
      all = all && end->getRetValue() != nullptr && IsTruth(end->getRetValue());
    }
  }
  return any && all;
}

// The conditions of `f` on what the daemon wrote that are kept, or given to
// another, and so not asked where they are written.
std::vector<const Expr *> KeptConditions(const FuseFunction &f,
                                         const Said &said) {
  Statements asked;
  absl::flat_hash_set<const Stmt *> in;
  for (const Stmt *s : f.stmts) {
    asked.TraverseStmt(const_cast<Expr *>(ConditionOf(s)));
    asked.TraverseStmt(const_cast<Expr *>(PredicateOf(s, f, said)));
    // What a call says that is a statement by itself is not kept.
    if (!llvm::isa<Expr, clang::DeclStmt, clang::ReturnStmt>(s)) {
      in.insert(s->child_begin(), s->child_end());
    }
  }
  in.insert(asked.all.begin(), asked.all.end());
  std::vector<const Expr *> kept;
  // One comes before its parts.
  for (const Stmt *s : f.stmts) {
    if (!llvm::isa<clang::BinaryOperator, clang::UnaryOperator,
                   clang::CallExpr>(s) ||
        in.contains(s) || AssignmentOf(s) != nullptr) {
      continue;
    }
    const auto *e = llvm::cast<Expr>(s);
    if ((IsTruth(e) || IsPredicate(e, said.program())) && said.Has(e, f)) {
      kept.push_back(e);
      Statements parts;
      parts.TraverseStmt(const_cast<Expr *>(e));
      in.insert(parts.all.begin(), parts.all.end());
    }
  }
  return kept;
}

// Adds how often `f`, which `head` names, asks each other condition.
void AddAsked(std::string_view head,
              const absl::btree_map<std::string, int> &asked,
              absl::btree_set<std::string> &rows) {
  for (const auto &[text, times] : asked) {
    std::string often = times == 1 ? "" : absl::StrCat(", ", times, " times");
    rows.insert(absl::StrCat(head, " asks ", text, often));
  }
}

// Adds the rows of `f`, and its claims: once, as each unit has a function that
// a header has.
void AddRows(std::string_view kernel, const FuseFunction &f, Said &said,
             const Askers &askers, std::string_view root,
             absl::btree_set<std::string> &rows, Values &values,
             Claims &claims) {
  std::string head = absl::StrCat(kernel, " ", f.where);
  std::string tail =
      absl::StrCat(" | for=", absl::StrJoin(askers.For(f.where), ", "));
  const Paths &paths = said.PathsOf(f);
  size_t rules = 0;
  absl::btree_map<std::string, int> asked;  // how often each other one is
  auto ask = [&](const std::string &text, const Expr &condition) {
    int &times = asked[text];
    times =
        IsInAnothersMacro(condition, f.decl->getASTContext()) ? 1 : times + 1;
  };
  for (const Stmt *s : f.stmts) {
    if (const Expr *value = PredicateOf(s, f, said)) {
      AddValues(*value, f.decl->getASTContext(), values);
      std::string text = WrittenAs(*value, f.decl->getASTContext());
      if (rows.insert(absl::StrCat(head, " reply#", ++rules, " holds if ", text,
                                   tail))
              .second) {
        AddClaimsOfPredicate(f, rules, *llvm::cast<clang::ReturnStmt>(s),
                             *value, said.program(), root, claims);
      }
    }
    std::optional<Condition> condition = ConditionOn(s, f, said, paths);
    if (!condition.has_value()) {
      continue;
    }
    AddValues(*ConditionOf(s), f.decl->getASTContext(), values);
    if (condition->ends.empty()) {
      ask(condition->text, *ConditionOf(s));
    } else if (rows.insert(absl::StrCat(head, " reply#", ++rules, " if ",
                                        condition->text, condition->ends, tail))
                   .second) {
      AddClaims(f, rules, *s, paths, said.program(), root, claims);
    }
  }
  for (const Expr *kept : KeptConditions(f, said)) {
    AddValues(*kept, f.decl->getASTContext(), values);
    ask(WrittenAs(*kept, f.decl->getASTContext()), *kept);
  }
  AddAsked(head, asked, rows);
}

}  // namespace

absl::StatusOr<Replies> ReplyRows(std::string_view kernel,
                                  std::span<ASTContext *const> units,
                                  std::string_view root,
                                  const ReadFunctions &read,
                                  std::span<const std::string> requests,
                                  std::span<const Opcode> opcodes) {
  FuseProgram program(units, root);
  Askers askers(program, requests, opcodes);
  ASSIGN_OR_RETURN(absl::flat_hash_set<std::string> records,
                   SaidRecords(kernel, units, program));
  ErrorNames errors(units);
  Said said(program, std::move(records), errors);
  absl::btree_set<std::string> rows;
  Values values;
  Replies replies;
  for (const auto &f : program.functions()) {
    AddRows(kernel, *f, said, askers, root, rows, values, replies.claims);
  }
  errors.AddNamed(rows, values);
  for (const auto &[name, value] : values) {
    rows.insert(absl::StrCat(kernel, " value ", name, " | ", value));
  }
  for (const auto &[name, rule] : read) {
    rows.insert(absl::StrCat(kernel, " rule ", name, " | ",
                             absl::StrJoin(rule.sources, " "), " | ",
                             rule.words));
  }
  replies.rows.assign(rows.begin(), rows.end());
  return replies;
}

}  // namespace dcfs

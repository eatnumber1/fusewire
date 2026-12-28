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
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/PrettyPrinter.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"
#include "kernel/extract/read_functions.h"
#include "kernel/extract/said.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::Expr;
using clang::Stmt;

// `e` as it is written, and, where that has a macro, with each as what it
// stands for, so that a constant that changes changes the row. Not for one with
// a statement in it, as WARN_ON's.
std::string Text(const Expr *absl_nonnull e, const ASTContext &context) {
  std::string written = SourceText(*e, context);
  Statements parts;
  parts.TraverseStmt(e);
  bool has_macro = false;
  for (const Stmt *s : parts.all) {
    if (llvm::isa<clang::StmtExpr>(s)) {
      return absl::StrCat("`", written, "`");
    }
    has_macro = has_macro || s->getBeginLoc().isMacroID();
  }
  if (!has_macro) {
    return absl::StrCat("`", written, "`");
  }
  std::string expanded;
  llvm::raw_string_ostream out(expanded);
  e->printPretty(out, nullptr, clang::PrintingPolicy(context.getLangOpts()));
  // The names min() and the like make are numbered over the unit.
  if (absl::StrContains(expanded, "__UNIQUE_ID")) {
    return absl::StrCat("`", written, "`");
  }
  return absl::StrCat(
      "`", written, "`, which is `",
      absl::StrJoin(
          absl::StrSplit(expanded, absl::ByAnyChar(" \n"), absl::SkipEmpty()),
          " "),
      "`");
}

// `returns -EIO`, `returns 0 or 1`, `goes on`; and what else each path does.
std::string TextOf(const Outcome &outcome) {
  auto add_number = [](std::string *absl_nonnull out, int64_t n) {
    absl::StrAppend(out, NumberText(n));
  };
  std::string text =
      outcome.returns.empty()
          ? "goes on"
          : absl::StrCat("returns ",
                         absl::StrJoin(outcome.returns, " or ", add_number),
                         outcome.goes_on ? " or goes on" : "");
  for (const std::string &mark : outcome.marks) {
    absl::StrAppend(&text, ", and ", mark);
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
    same->second.push_back(way.of == nullptr ? "else"
                                             : Text(way.of->getLHS(), context));
  }
  if (ends.size() < 2) {
    return "";
  }
  std::string text;
  for (const auto &[outcome, cases] : ends) {
    absl::StrAppend(&text, " | ", absl::StrJoin(cases, ", "), ": ",
                    TextOf(outcome));
  }
  return text;
}

// Whether `e` asks only whether a number is an error or none, as `if (err)`: it
// is the caller's of whoever refused, not a rule of its own.
bool AsksForAnError(const Expr *absl_nonnull e, const ASTContext &context) {
  const Expr *bare = e->IgnoreParenCasts();
  if (const auto *no = llvm::dyn_cast<clang::UnaryOperator>(bare);
      no != nullptr && no->getOpcode() == clang::UO_LNot) {
    bare = no->getSubExpr()->IgnoreParenCasts();
  }
  const auto *less = llvm::dyn_cast<clang::BinaryOperator>(bare);
  Expr::EvalResult than;
  if (less != nullptr && less->getOpcode() == clang::BO_LT &&
      less->getRHS()->EvaluateAsInt(than, context) &&
      than.Val.getInt().isZero()) {
    bare = less->getLHS()->IgnoreParenCasts();
  }
  // The kernel's errors are below 0.
  return NamedVariable(bare) != nullptr &&
         bare->getType()->isSignedIntegerType();
}

// Whether `outcome` is that there was no memory.
bool LacksMemory(const Outcome &outcome) {
  return !outcome.goes_on && outcome.marks.empty() &&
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
// empty for the same, and for a pointer that there was no memory for.
std::string SidesOf(const Stmt *absl_nonnull s, const Expr *absl_nonnull asks,
                    const Paths &paths, bool refuses) {
  std::optional<Outcome> then = paths.After(*s, true);
  std::optional<Outcome> otherwise = paths.After(*s, false);
  if (!then.has_value() || !otherwise.has_value() ||
      (AsksForAPointer(asks) &&
       (LacksMemory(*then) || LacksMemory(*otherwise))) ||
      (refuses && then->Refuses() == otherwise->Refuses()) ||
      !Differ(*then, *otherwise)) {
    return "";
  }
  return absl::StrCat(" | then ", TextOf(*then), " | else ",
                      TextOf(*otherwise));
}

// ` where `X`, not `Y``: the conditions on an answer that decide at once
// whether `branch`, which asks for `asks`, is run; empty for none.
std::string WhereOf(const Stmt *absl_nonnull branch,
                    const Expr *absl_nonnull asks, const FuseFunction &f,
                    Said &said) {
  const ASTContext &context = f.decl->getASTContext();
  absl::btree_set<std::string> around;
  for (const Paths::Side &each : said.Around(branch, asks, f)) {
    if (!AsksForAnError(each.condition, context)) {
      around.insert(absl::StrCat(each.holds ? "" : "not ",
                                 Text(each.condition, context)));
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
      AsksForAnError(branch->getCond(), context)) {
    return std::nullopt;
  }
  std::string ends = SidesOf(s, branch->getCond(), paths, /*refuses=*/true);
  if (ends.empty()) {
    return std::nullopt;
  }
  // What is kept is of another answer than the one that is at hand.
  bool of_this = absl::c_any_of(
      said.Around(s, branch->getCond(), f), [&](const Paths::Side &each) {
        return !AsksForAnError(each.condition, context) &&
               said.KeptIn(each.condition).empty();
      });
  if (!of_this) {
    return std::nullopt;
  }
  return Condition{.text = absl::StrCat(Text(branch->getCond(), context),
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
  Condition found = {.text = Text(condition, context)};
  if (const auto *choice = llvm::dyn_cast<clang::SwitchStmt>(s)) {
    found.ends = EndsOf(*choice, paths, context);
    return found;
  }
  if (!llvm::isa<clang::IfStmt, clang::ConditionalOperator>(s) ||
      AsksForAnError(condition, context)) {
    return found;
  }
  found.ends = SidesOf(s, condition, paths, /*refuses=*/false);
  if (!found.ends.empty()) {
    absl::StrAppend(&found.text, WhereOf(s, condition, f, said));
  }
  return found;
}

// Adds the rows of `f`.
void AddRows(std::string_view kernel, const FuseFunction &f, Said &said,
             const Askers &askers, absl::btree_set<std::string> &rows) {
  std::string head = absl::StrCat(kernel, " ", f.where);
  std::string tail =
      absl::StrCat(" | for=", absl::StrJoin(askers.For(f.where), ", "));
  const Paths &paths = said.PathsOf(f);
  size_t rules = 0;
  absl::btree_map<std::string, int> asked;  // how often each other one is
  for (const Stmt *s : f.stmts) {
    if (const Expr *value = PredicateOf(s, f, said)) {
      rows.insert(absl::StrCat(head, " reply#", ++rules, " holds if ",
                               Text(value, f.decl->getASTContext()), tail));
    }
    std::optional<Condition> condition = ConditionAt(s, f, said, paths);
    if (!condition.has_value()) {
      condition = ConditionUnder(s, f, said, paths);
    }
    if (!condition.has_value()) {
      continue;
    }
    if (condition->ends.empty()) {
      ++asked[condition->text];
    } else {
      rows.insert(absl::StrCat(head, " reply#", ++rules, " if ",
                               condition->text, condition->ends, tail));
    }
  }
  for (const auto &[text, times] : asked) {
    std::string often = times == 1 ? "" : absl::StrCat(", ", times, " times");
    rows.insert(absl::StrCat(head, " asks ", text, often));
  }
}

}  // namespace

absl::StatusOr<std::vector<std::string>> ReplyRows(
    std::string_view kernel, std::span<ASTContext *const> units,
    std::string_view root, const ReadFunctions &read,
    std::span<const std::string> requests, std::span<const Opcode> opcodes) {
  FuseProgram program(units, root);
  Askers askers(program, requests, opcodes);
  ASSIGN_OR_RETURN(absl::flat_hash_set<std::string> records,
                   SaidRecords(kernel, units, program));
  Said said(program, std::move(records));
  absl::btree_set<std::string> rows;
  for (const auto &f : program.functions()) {
    AddRows(kernel, *f, said, askers, rows);
  }
  for (const auto &[name, rule] : read) {
    rows.insert(absl::StrCat(kernel, " rule ", name, " | ",
                             absl::StrJoin(rule.sources, " "), " | ",
                             rule.words));
  }
  return std::vector<std::string>(rows.begin(), rows.end());
}

}  // namespace dcfs

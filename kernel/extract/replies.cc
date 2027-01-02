// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/replies.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <iterator>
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
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/claims.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/read_functions.h"
#include "kernel/extract/refusals.h"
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

// Takes from `outcome` what it says of a pointer whose functions are too many
// to follow: that tells no side from another, as nobody says what they do.
Marks TakePointers(Outcome &outcome) {
  Marks taken;
  absl::erase_if(outcome.may, [&](const Mark &mark) {
    bool is_pointer = mark.kind == Mark::Kind::kByPointer;
    if (is_pointer) {
      taken.insert(mark);
    }
    return is_pointer;
  });
  return taken;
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
  // ` | both END`, when that is more than `goes on`.
  std::string both = {};
};

// ` | both END` of sides that each come to `end`, and that may do what is not
// said of `pointers`; empty where the function goes on and does nothing else
// that is known (reply_conditions.txt says that of all of its rows).
std::string BothOf(Outcome end, Marks pointers, const ErrorNames &errors) {
  end = Plain(std::move(end));
  if (end == Outcome{.goes_on = true}) {
    return "";
  }
  end.may.merge(pointers);
  return absl::StrCat(" | both ", TextOf(end, errors));
}

// Gives `found` ` | A: END | B: END | else: END`, the ends of a `switch`.
void AddEnds(const clang::SwitchStmt &choice, const Paths &paths,
             const ASTContext &context, Condition &found) {
  std::vector<std::pair<Outcome, std::vector<std::string>>> ends;
  Marks pointers;
  for (Paths::Way &way : paths.AfterEach(choice)) {
    pointers.merge(TakePointers(way.outcome));
    auto same = absl::c_find_if(
        ends, [&](const auto &end) { return end.first == way.outcome; });
    if (same == ends.end()) {
      same = ends.insert(ends.end(), {way.outcome, {}});
    }
    same->second.push_back(
        way.of == nullptr ? "else" : WrittenAs(*way.of->getLHS(), context));
  }
  if (ends.size() == 1) {
    found.both = BothOf(std::move(ends.front().first), std::move(pointers),
                        paths.errors());
    return;
  }
  for (auto &[outcome, cases] : ends) {
    outcome.may.insert(pointers.begin(), pointers.end());
    absl::StrAppend(&found.ends, " | ", absl::StrJoin(cases, ", "), ": ",
                    TextOf(outcome, paths.errors()));
  }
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
  if (!then.has_value() || !otherwise.has_value()) {
    return "";
  }
  Marks by_then = TakePointers(*then);
  Marks by_otherwise = TakePointers(*otherwise);
  if ((AsksForAPointer(asks) &&
       ((LacksMemory(*then) && !otherwise->MayRefuse()) ||
        (LacksMemory(*otherwise) && !then->MayRefuse()))) ||
      (refuses && !then->MayRefuse() && !otherwise->MayRefuse()) ||
      !Differ(*then, *otherwise)) {
    return "";
  }
  then->may.merge(by_then);
  otherwise->may.merge(by_otherwise);
  return absl::StrCat(" | then ", TextOf(*then, paths.errors()), " | else ",
                      TextOf(*otherwise, paths.errors()));
}

// ` | both END`, for what both sides of `s` come to; empty where they differ.
std::string SameSides(const Stmt *absl_nonnull s, const Paths &paths) {
  std::optional<Outcome> then = paths.After(*s, true);
  std::optional<Outcome> otherwise = paths.After(*s, false);
  if (!then.has_value() || !otherwise.has_value()) {
    return "";
  }
  Marks pointers = TakePointers(*then);
  pointers.merge(TakePointers(*otherwise));
  return Plain(*then) == Plain(*otherwise)
             ? BothOf(*std::move(then), std::move(pointers), paths.errors())
             : "";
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

// ` where `X`, not `Y``: when `end`, a `return` of `f` of whether `value`
// holds, is run, whatever that is on, so that the row is not taken for all that
// `f` returns; empty where it is the only one. What is asked there and that `f`
// may come there by either side of, as the cases of a `switch`, is said to be.
std::string WhereItReturns(const clang::ReturnStmt &end, const Expr &value,
                           const FuseFunction &f, const Paths &paths) {
  const ASTContext &context = f.decl->getASTContext();
  absl::flat_hash_set<const Expr *> said;
  absl::btree_set<std::string> around;
  for (const Paths::Side &each : paths.Around(&end, &value, /*past=*/true)) {
    said.insert(each.condition);
    around.insert(absl::StrCat(each.holds ? "" : "not ",
                               WrittenAs(*each.condition, context)));
  }
  std::string where = absl::StrJoin(around, ", ");
  if (absl::c_any_of(paths.DecidingAll(&end), [&](const Expr *absl_nullable c) {
        return !said.contains(c);
      })) {
    absl::StrAppend(&where, where.empty() ? "" : ", ", "more that it asked");
  }
  return where.empty() ? "" : absl::StrCat(" where ", where);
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
    AddEnds(*choice, paths, context, found);
    return found;
  }
  if (!llvm::isa<clang::IfStmt, clang::ConditionalOperator>(s) ||
      AsksForAnError(condition, f, said)) {
    return found;
  }
  found.ends = SidesOf(s, condition, paths, /*refuses=*/false);
  if (found.ends.empty()) {
    found.both = SameSides(s, paths);
  } else {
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

// Whether `s` calls a function that only says whether something holds, whatever
// its type is, as its code has it.
bool IsPredicate(const Stmt *absl_nonnull s, const FuseProgram &program) {
  const clang::FunctionDecl *callee = CalleeOf(s);
  // Another unit may have the code.
  if (const FuseFunction *ours = program.Ours(callee)) {
    callee = ours->decl;
  }
  Statements parts;
  if (const Stmt *body = callee == nullptr ? nullptr : callee->getBody()) {
    parts.TraverseStmt(const_cast<Stmt *>(body));
  }
  bool any = false;
  bool all = true;
  for (const Stmt *each : parts.all) {
    if (const auto *end = llvm::dyn_cast<clang::ReturnStmt>(each)) {
      any = true;
      all = all && end->getRetValue() != nullptr && IsTruth(end->getRetValue());
    }
  }
  return any && all;
}

// The functions that return an integer, on some architecture, have no code in
// the units, and are known to give a number or an error, and not whether
// something holds.
constexpr auto kGiveNumbers = std::to_array<std::string_view>({
    "__builtin_clzll",
    "__builtin_expect",
    "_printk",
    "add_to_pipe",
    "alloc_pages_bulk_noprof",
    "backing_file_mmap",
    "backing_file_read_iter",
    "backing_file_splice_read",
    "backing_file_splice_write",
    "backing_file_write_iter",
    "copy_folio_from_iter_atomic",
    "copy_splice_read",
    "direct_write_fallback",
    "div64_u64",
    "filemap_splice_read",
    "filemap_write_and_wait_range",
    "from_kgid",
    "from_kgid_munged",
    "from_kuid",
    "from_kuid_munged",
    "full_name_hash",
    "idr_alloc_cyclic",
    "import_ubuf",
    "invalidate_inode_pages2_range",
    "io_buffer_register_bvec",
    "io_buffer_unregister",
    "io_uring_cmd_import_fixed",
    "iov_iter_extract_pages",
    "iov_iter_npages",
    "iter_file_splice_write",
    "prepare_to_wait_event",
    "security_dentry_init_security",
    "simple_read_from_buffer",
    "sprintf",
    "strlen",
    "strnlen",
    "super_setup_bdi_name",
    "timespec64_to_jiffies",
    "vfs_fadvise",
    "vfs_setpos",
});

// The function that `e` calls when nobody knows whether it says that something
// holds; empty for none.
std::string_view UnknownIn(const Expr &e, const FuseProgram &program) {
  const clang::FunctionDecl *callee = CalleeOf(&e);
  return callee != nullptr && program.Ours(callee) == nullptr &&
                 !callee->hasBody() && e.getType()->isIntegerType() &&
                 !e.getType()->isBooleanType() &&
                 !absl::c_contains(kGiveNumbers, NameOf(callee))
             ? NameOf(callee)
             : "";
}

// The conditions of `f` on what the daemon wrote that are kept, or given to
// another, and so not asked where they are written. `unknown` is given each
// function that one may call so.
std::vector<const Expr *> KeptConditions(
    const FuseFunction &f, const Said &said,
    absl::btree_set<std::string> &unknown) {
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
    if (!said.Has(e, f)) {
      continue;
    }
    if (std::string_view name = UnknownIn(*e, said.program()); !name.empty()) {
      unknown.emplace(name);
    }
    if (IsTruth(e) || IsPredicate(e, said.program())) {
      kept.push_back(e);
      Statements parts;
      parts.TraverseStmt(const_cast<Expr *>(e));
      in.insert(parts.all.begin(), parts.all.end());
    }
  }
  return kept;
}

// How often a function asks each condition that has no number, by its text and
// what both its sides come to.
using AskedTimes = absl::btree_map<std::pair<std::string, std::string>, int>;

// Counts one of `f`, `condition`, which is `text`; `both` is of Condition.
void Ask(std::string text, const Expr &condition, std::string both,
         const FuseFunction &f, AskedTimes &asked) {
  // The `if` in a WARN_ON asks what it is given again, and refuses nothing.
  bool is_again = IsInAnothersMacro(condition, f.decl->getASTContext());
  int &times = asked[{std::move(text), is_again ? "" : std::move(both)}];
  times = is_again ? 1 : times + 1;
}

// Adds those of `f`, which `head` names.
void AddAsked(std::string_view head, const AskedTimes &asked,
              absl::btree_set<std::string> &rows) {
  for (const auto &[condition, times] : asked) {
    std::string often = times == 1 ? "" : absl::StrCat(", ", times, " times");
    rows.insert(
        absl::StrCat(head, " asks ", condition.first, often, condition.second));
  }
}

// What a function refuses by, of its conditions that have a row: their sides
// that refuse, and the rows.
struct Ruled {
  std::vector<RefusingSide> sides = {};
  std::vector<std::string> rules = {};
};

// The sides of `s` that refuse.
std::vector<RefusingSide> RefusingSidesOf(const Stmt &s, const Paths &paths) {
  std::vector<RefusingSide> sides;
  if (const auto *choice = llvm::dyn_cast<clang::SwitchStmt>(&s)) {
    for (const Paths::Way &way : paths.AfterEach(*choice)) {
      if (way.outcome.Refuses()) {
        sides.push_back({.branch = &s, .edge = way.edge});
      }
    }
    return sides;
  }
  for (unsigned edge : {0U, 1U}) {
    // A condition has a row only where a path goes either side.
    if (paths.After(s, edge == 0).value_or(Outcome{}).Refuses()) {
      sides.push_back({.branch = &s, .edge = edge});
    }
  }
  return sides;
}

// Adds those of `s`, which has the row reply#`number`.
void AddRuled(const Stmt &s, const Paths &paths, size_t number, Ruled &by) {
  std::vector<RefusingSide> sides = RefusingSidesOf(s, paths);
  if (!sides.empty()) {
    absl::c_move(sides, std::back_inserter(by.sides));
    by.rules.push_back(absl::StrCat("reply#", number));
  }
}

// How a `refusals` row ends where nothing else refuses.
constexpr std::string_view kNone = " | else none";

// The row that `head` begins: what `f` refuses by but `by`.
std::string RefusalsRow(std::string_view head, const FuseFunction &f,
                        const Paths &paths, const Ruled &by) {
  Refusals found = RefusalsBut(f, paths, by.sides);
  std::string row = absl::StrCat(
      head,
      " refusals | by=", by.rules.empty() ? "-" : absl::StrJoin(by.rules, ","));
  size_t by_rules = row.size();
  if (!found.returns.empty()) {
    auto add_number = [&](std::string *absl_nonnull out, int64_t n) {
      absl::StrAppend(out, paths.errors().TextOf(n));
    };
    absl::StrAppend(&row, " | else returns ",
                    absl::StrJoin(found.returns, " or ", add_number));
  }
  if (!found.gives.empty()) {
    absl::StrAppend(&row, " | else gives ", absl::StrJoin(found.gives, ", "));
  }
  for (const auto &[field, what] : found.stores) {
    absl::StrAppend(&row, " | else stores ", absl::StrJoin(what, " or "),
                    " in ", field);
  }
  for (const Mark &mark : found.does) {
    absl::StrAppend(&row, " | else ", mark.Text(/*may=*/true));
  }
  return row.size() == by_rules ? absl::StrCat(row, kNone) : row;
}

// How a `refusals` row goes on where the function asks more of the daemon's
// answer than its `reply` rows, or may.
constexpr std::string_view kAtLeast = " | at least these";

// What the functions have rows of.
struct Found {
  absl::btree_set<std::string> rows = {};
  Values values = {};
  absl::btree_set<std::string> unknown = {};  // KeptConditions
  absl::btree_set<std::string> unfollowed = {};
  absl::btree_map<std::string, std::string> refusals = {};  // by function
  absl::btree_set<std::string> may_ask_more = {};  // AddAtLeast, by function
  // The conditions, and the `return`s of a predicate, that have a row, or that
  // need none, as they only ask whether somebody refused (AsksForAnError).
  absl::flat_hash_set<const Stmt *> are_said = {};
};

// Adds a row for each store of `f` that is not followed, and notes its
// conditions that need none.
void AddUnfollowed(std::string_view kernel, const FuseFunction &f, Said &said,
                   Found &found) {
  for (const Stmt *s : f.stmts) {
    const Expr *condition = ConditionOf(s);
    if (condition != nullptr && AsksForAnError(condition, f, said)) {
      found.are_said.insert(s);
    }
    for (std::string_view store : said.Unfollowed(s, f)) {
      found.unfollowed.insert(absl::StrCat(kernel, " unfollowed ", store));
    }
  }
}

// Says of `f` that it may ask more, where it does when each store is followed,
// as `said` has it by now.
void AddAtLeast(std::string_view kernel, const FuseFunction &f, Said &said,
                Found &found) {
  const Paths &paths = said.PathsOf(f);
  bool more = absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    if (found.are_said.contains(s)) {
      return false;
    }
    std::optional<Condition> condition = ConditionOn(s, f, said, paths);
    return PredicateOf(s, f, said) != nullptr ||
           (condition.has_value() && !condition->ends.empty());
  });
  if (more) {
    std::string head = absl::StrCat(kernel, " ", f.where);
    found.refusals.try_emplace(head, RefusalsRow(head, f, paths, Ruled()));
    found.may_ask_more.insert(std::move(head));
  }
}

// Adds the rows of `f`, and its claims: once, as each unit has a function that
// a header has.
void AddRows(std::string_view kernel, const FuseFunction &f, Said &said,
             const Askers &askers, std::string_view root, Found &found,
             Claims &claims) {
  auto &[rows, values, unknown, unfollowed, refusals, may_ask_more, are_said] =
      found;
  std::string head = absl::StrCat(kernel, " ", f.where);
  std::string tail =
      absl::StrCat(" | for=", absl::StrJoin(askers.For(f.where), ", "));
  const Paths &paths = said.PathsOf(f);
  size_t rules = 0;
  AskedTimes asked;
  Ruled by;
  bool asks = false;
  for (const Stmt *s : f.stmts) {
    if (const Expr *value = PredicateOf(s, f, said)) {
      are_said.insert(s);
      AddValues(*value, f.decl->getASTContext(), values);
      const auto *end = llvm::cast<clang::ReturnStmt>(s);
      std::string text =
          absl::StrCat(WrittenAs(*value, f.decl->getASTContext()),
                       WhereItReturns(*end, *value, f, paths));
      if (rows.insert(absl::StrCat(head, " reply#", ++rules, " holds if ", text,
                                   tail))
              .second) {
        AddClaimsOfPredicate(f, rules, *end, *value, said.program(), root,
                             claims);
      }
    }
    std::optional<Condition> condition = ConditionOn(s, f, said, paths);
    if (!condition.has_value()) {
      continue;
    }
    asks = true;
    AddValues(*ConditionOf(s), f.decl->getASTContext(), values);
    if (condition->ends.empty()) {
      Ask(condition->text, *ConditionOf(s), condition->both, f, asked);
      continue;
    }
    are_said.insert(s);
    if (rows.insert(absl::StrCat(head, " reply#", ++rules, " if ",
                                 condition->text, condition->ends, tail))
            .second) {
      AddClaims(f, rules, *s, paths, said.program(), root, claims);
    }
    AddRuled(*s, paths, rules, by);
  }
  for (const Expr *kept : KeptConditions(f, said, unknown)) {
    AddValues(*kept, f.decl->getASTContext(), values);
    Ask(WrittenAs(*kept, f.decl->getASTContext()), *kept, /*both=*/"", f,
        asked);
  }
  AddAsked(head, asked, rows);
  if (asks) {
    refusals.emplace(head, RefusalsRow(head, f, paths, by));
  }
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
  Replies replies;
  Found found;
  for (const auto &f : program.functions()) {
    AddRows(kernel, *f, said, askers, root, found, replies.claims);
    AddUnfollowed(kernel, *f, said, found);
  }
  said.FollowAll();
  for (const auto &f : program.functions()) {
    AddAtLeast(kernel, *f, said, found);
  }
  auto &rows = found.rows;
  absl::btree_set<std::string> refusals = std::move(found.unfollowed);
  for (const auto &[function, row] : found.refusals) {
    refusals.insert(found.may_ask_more.contains(function)
                        ? absl::StrCat(absl::StripSuffix(row, kNone), kAtLeast)
                        : row);
  }
  if (!found.unknown.empty()) {
    return FailedPreconditionErrorBuilder()
           << kernel << ": what fs/fuse makes of the daemon's answer with "
           << absl::StrJoin(found.unknown, ", ")
           << " may be a condition: read whether each returns a number or an "
              "error, and add it to kGiveNumbers (replies.cc), or whether it "
              "says that something holds, which needs a row";
  }
  errors.AddNamed(rows, found.values);
  errors.AddNamed(refusals, found.values);
  for (const auto &[name, value] : found.values) {
    rows.insert(absl::StrCat(kernel, " value ", name, " | ", value));
  }
  for (const auto &[name, rule] : read) {
    rows.insert(absl::StrCat(kernel, " rule ", name, " | ",
                             absl::StrJoin(rule.sources, " "), " | ",
                             rule.words));
  }
  replies.rows.assign(rows.begin(), rows.end());
  replies.refusals.assign(refusals.begin(), refusals.end());
  return replies;
}

}  // namespace dcfs

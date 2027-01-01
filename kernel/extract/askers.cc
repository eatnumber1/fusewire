// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/askers.h"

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
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/program.h"
#include "kernel/extract/table.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

constexpr std::string_view kUnknown = "?";

// The function that `s` names; null when it names none.
const clang::FunctionDecl *absl_nullable Named(
    const clang::Stmt *absl_nonnull s) {
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
  return ref == nullptr ? nullptr
                        : llvm::dyn_cast<clang::FunctionDecl>(ref->getDecl());
}

// The notification `s` is the case of; empty for anything else.
std::string NotificationOf(const clang::CaseStmt &s) {
  const auto *ref =
      llvm::dyn_cast<clang::DeclRefExpr>(s.getLHS()->IgnoreParenImpCasts());
  std::string name = ref == nullptr ? "" : ref->getDecl()->getNameAsString();
  // Of a range the others are not named.
  return absl::StartsWith(name, "FUSE_NOTIFY_") && s.getRHS() == nullptr ? name
                                                                         : "";
}

// Whether nothing after `s`, a statement of a `switch`, is run because it was:
// not known, and so said not to be, of an `if` that leaves on both sides.
bool Leaves(const clang::Stmt *absl_nullable s) {
  for (;;) {
    if (const auto *label = llvm::dyn_cast_or_null<clang::SwitchCase>(s)) {
      s = label->getSubStmt();
    } else if (const auto *block =
                   llvm::dyn_cast_or_null<clang::CompoundStmt>(s)) {
      s = block->body_empty() ? nullptr : block->body_back();
    } else {
      return llvm::isa_and_nonnull<clang::BreakStmt, clang::ReturnStmt,
                                   clang::GotoStmt, clang::ContinueStmt>(s);
    }
  }
}

// A statement of a `switch` on a notification's code.
struct Step {
  const clang::Stmt *absl_nonnull s;
  absl::btree_set<std::string> names = {};  // the notifications it is run for
  bool also_else = false;                   // whether it is for another too
};

// The notifications that `choice` has a case of, when a path may come into it
// but by the labels that `seen` counts; none otherwise.
absl::btree_set<std::string> OfOtherWaysIn(const clang::SwitchStmt &choice,
                                           int seen) {
  absl::btree_set<std::string> all;
  for (const clang::SwitchCase *absl_nullable label =
           choice.getSwitchCaseList();
       label != nullptr; label = label->getNextSwitchCase()) {
    --seen;
    const auto *of = llvm::dyn_cast<clang::CaseStmt>(label);
    if (std::string name = of == nullptr ? "" : NotificationOf(*of);
        !name.empty()) {
      all.insert(std::move(name));
    }
  }
  Statements parts;
  parts.TraverseStmt(const_cast<clang::Stmt *>(choice.getBody()));
  bool any = seen != 0 ||
             absl::c_any_of(parts.all, [](const clang::Stmt *absl_nonnull s) {
               return llvm::isa<clang::LabelStmt>(s);
             });
  return any ? all : absl::btree_set<std::string>{};
}

// Adds to `step` what the labels that `s` begins with are of, and gives how
// many they are.
int AddLabels(const clang::Stmt *absl_nonnull s, Step &step) {
  int labels = 0;
  for (const auto *label = llvm::dyn_cast<clang::SwitchCase>(s);
       label != nullptr;
       label = llvm::dyn_cast<clang::SwitchCase>(label->getSubStmt())) {
    ++labels;
    const auto *of = llvm::dyn_cast<clang::CaseStmt>(label);
    if (std::string name = of == nullptr ? "" : NotificationOf(*of);
        !name.empty()) {
      step.names.insert(std::move(name));
    } else {
      step.also_else = true;
    }
  }
  return labels;
}

// The statements of `choice`, each with what it is run for: the cases before
// it, back to one that leaves. Where a path may come in by another way, each is
// for all of them: too many rather than too few.
std::vector<Step> StepsOf(const clang::SwitchStmt &choice) {
  std::vector<Step> steps;
  std::vector<const clang::Stmt *> body = {choice.getBody()};
  if (const auto *block = llvm::dyn_cast<clang::CompoundStmt>(body.front())) {
    body.assign(block->body_begin(), block->body_end());
  }
  bool left = false;
  int seen = 0;
  for (const clang::Stmt *s : body) {
    Step step = {.s = s};
    if (!steps.empty() && !(left && llvm::isa<clang::SwitchCase>(s))) {
      step.names = steps.back().names;
      step.also_else = steps.back().also_else;
    }
    seen += AddLabels(s, step);
    steps.push_back(std::move(step));
    left = Leaves(s);
  }
  absl::btree_set<std::string> all = OfOtherWaysIn(choice, seen);
  if (!all.empty()) {
    for (Step &step : steps) {
      step.names = all;
      step.also_else = true;
    }
  }
  return steps;
}

}  // namespace

// `KERNEL FILE:FUNC#N derived | ... | op=N[TEXT] | ...`, or a refusal of that
// form: a request that FUNC makes. (Those that FUNC sends it by are found by
// who calls them: For.)
void Askers::AddRequest(std::string_view row,
                        const absl::btree_map<int64_t, std::string> &names) {
  std::vector<std::string_view> words = absl::StrSplit(row, ' ');
  std::vector<std::string_view> site = absl::StrSplit(words[1], '#');
  if (site.size() < 2) {
    return;  // it is of a function, not of a request it makes
  }
  absl::StatusOr<std::optional<OpField>> op = OpFieldOf(row);
  auto name =
      op.ok() && op->has_value() ? names.find((*op)->value) : names.end();
  requests_[std::string(site[0])].emplace(name == names.end() ? kUnknown
                                                              : name->second);
}

// The functions that are run for a notification, each with that; `notified`
// gets where `choice` names them for nothing else.
void Askers::AddCases(const clang::SwitchStmt &choice,
                      const FuseProgram &program,
                      absl::flat_hash_set<const clang::Stmt *> &notified) {
  for (const Step &step : StepsOf(choice)) {
    if (step.names.empty()) {
      continue;
    }
    Statements parts;
    parts.TraverseStmt(const_cast<clang::Stmt *>(step.s));
    for (const clang::Stmt *part : parts.all) {
      if (const FuseFunction *callee = program.Ours(Named(part))) {
        entries_[callee->where].insert(step.names.begin(), step.names.end());
        if (!step.also_else) {
          notified.insert(part);
        }
      }
    }
  }
}

void Askers::AddCalls(const FuseFunction &f, const FuseProgram &program) {
  absl::flat_hash_set<const clang::Stmt *> notified;
  for (const clang::Stmt *s : f.stmts) {
    if (const auto *choice = llvm::dyn_cast<clang::SwitchStmt>(s)) {
      AddCases(*choice, program, notified);
    }
  }
  for (const clang::Stmt *s : f.stmts) {
    const FuseFunction *callee = program.Ours(Named(s));
    if (callee != nullptr && !notified.contains(s)) {
      calls_[f.where].insert(callee->where);
      callers_[callee->where].insert(f.where);
    }
  }
}

// The functions that a struct at file scope holds, each by its field.
void Askers::AddTables(const FuseProgram &program) {
  for (const clang::VarDecl *var : program.variables()) {
    const auto *list = var->hasInit()
                           ? llvm::dyn_cast<clang::InitListExpr>(var->getInit())
                           : nullptr;
    if (list == nullptr || !var->getType()->isRecordType()) {
      continue;
    }
    for (const auto &[field, value] : FieldsOf(list)) {
      if (const FuseFunction *f =
              program.Ours(Named(value->IgnoreParenCasts()))) {
        entries_[f->where].insert(
            absl::StrCat(var->getNameAsString(), ".", field));
      }
    }
  }
}

Askers::Askers(const FuseProgram &program,
               std::span<const std::string> requests,
               std::span<const Opcode> opcodes) {
  absl::btree_map<int64_t, std::string> names;
  for (const Opcode &opcode : opcodes) {
    names.emplace(opcode.value, opcode.name);
  }
  for (const std::string &row : requests) {
    AddRequest(row, names);
  }
  for (const auto &f : program.functions()) {
    AddCalls(*f, program);
  }
  AddTables(program);
}

void Askers::AddOwn(const std::string &where,
                    absl::btree_set<std::string> &found) const {
  if (auto own = requests_.find(where); own != requests_.end()) {
    found.insert(own->second.begin(), own->second.end());
  }
}

void Askers::AddOfCallees(const std::string &where,
                          absl::btree_set<std::string> &found) const {
  if (auto called = calls_.find(where); called != calls_.end()) {
    for (const std::string &callee : called->second) AddOwn(callee, found);
  }
}

bool Askers::AddEntries(const std::string &where,
                        absl::btree_set<std::string> &found) const {
  auto entries = entries_.find(where);
  if (entries != entries_.end()) {
    found.insert(entries->second.begin(), entries->second.end());
  }
  return entries != entries_.end();
}

void Askers::AddCallers(const std::string &where,
                        absl::btree_set<std::string> &found) const {
  absl::btree_set<std::string> seen = {where};
  std::vector<std::string> work = {where};
  while (!work.empty()) {
    std::string at = work.back();
    work.pop_back();
    AddOfCallees(at, found);
    if (requests_.contains(at)) {
      AddOwn(at, found);
      continue;
    }
    bool is_entry = AddEntries(at, found);
    auto callers = callers_.find(at);
    if (callers == callers_.end()) {
      if (!is_entry) found.emplace(kUnknown);
      continue;
    }
    for (const std::string &caller : callers->second) {
      if (seen.insert(caller).second) work.push_back(caller);
    }
  }
}

absl::btree_set<std::string> Askers::EntriesOf(const std::string &where) const {
  absl::btree_set<std::string> found;
  AddEntries(where, found);
  return found;
}

absl::btree_set<std::string> Askers::For(const std::string &where) const {
  absl::btree_set<std::string> found;
  if (requests_.contains(where)) {
    AddOwn(where, found);
    return found;
  }
  AddCallers(where, found);
  return found;
}

}  // namespace dcfs

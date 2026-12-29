// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/locks.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/lock_runner.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/program.h"
#include "kernel/extract/reply_runner.h"
#include "kernel/extract/table.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

// Those of `requests`: `KERNEL FILE:FUNC#N derived | via=CALLEE | op=N[TEXT]`
// (table.txt). One that has no such `op` is not sent.
Sites SitesOf(std::span<const std::string> requests,
              std::span<const Opcode> opcodes) {
  Sites sites;
  for (std::string_view row : requests) {
    std::vector<std::string_view> parts = absl::StrSplit(row, " | ");
    std::vector<std::string_view> words =
        absl::StrSplit(parts.front(), absl::ByAnyChar(" #"));
    if (parts.size() < 2 || words.size() < 2 ||
        !absl::ConsumePrefix(&parts[1], "via=")) {
      continue;
    }
    absl::StatusOr<std::optional<OpField>> op = OpFieldOf(row);
    if (!op.ok() || !op->has_value()) {
      continue;
    }
    for (const Opcode &one : opcodes) {
      if (one.value == (*op)->value) {
        sites[SiteOf(words[1], parts[1])].insert(one.name);
      }
    }
  }
  return sites;
}

// `holds ` and each of `sets`.
std::string Text(const absl::btree_set<PathLog> &sets) {
  return absl::StrCat(
      "holds ",
      absl::StrJoin(sets, " or ",
                    [](std::string *absl_nonnull out, const PathLog &one) {
                      absl::StrAppend(out, one.empty() ? "nothing" : "",
                                      absl::StrJoin(one, " and "));
                    }));
}

// Adds the rows of `f`.
void AddRows(std::string_view kernel, const FuseFunction &f,
             const LocksKnown &known, std::vector<std::string> &rows) {
  PathLog given;
  std::optional<LockRunner> run(std::in_place, known, f, given);
  run->Follow(f);
  // A lock that it only lets go of is one that it was given.
  while (!run->lacks().empty() && given.insert(run->lacks()).second) {
    run.emplace(known, f, given);
    run->Follow(f);
  }
  if (!run->why().empty()) {
    rows.push_back(absl::StrCat(kernel, " ", f.where,
                                " not derived: locks: ", run->why()));
    return;
  }
  std::string row = absl::StrCat(kernel, " locks ", f.where);
  absl::btree_set<std::string> notified =
      NotificationsOf(*known.askers, f.where);
  if (!notified.empty()) {
    absl::StrAppend(&row, " for ", absl::StrJoin(notified, ","));
  }
  for (const std::string &one : given) {
    rows.push_back(absl::StrCat(row, " | is given ", one));
  }
  for (const std::string &one : run->leaves()) {
    rows.push_back(absl::StrCat(row, " | leaves ", one));
  }
  auto add = [&](std::string_view what, const LockSets &sets) {
    for (const auto &[of, held] : sets) {
      rows.push_back(
          absl::StrCat(row, " | ", what, " ", of, " | ", Text(held)));
    }
  };
  add("waits for", run->waits());
  add("queues", run->queues());
  add("takes", run->takes());
}

}  // namespace

std::vector<std::string> LockRows(std::string_view kernel,
                                  std::span<clang::ASTContext *const> units,
                                  std::string_view root,
                                  std::span<const std::string> requests,
                                  std::span<const Opcode> opcodes) {
  FuseProgram program(units, root);
  ReplyFunctions waiting(program, requests, opcodes, WaitsForAnswer);
  Lockers lockers;
  auto itself = [&](const FuseFunction &f) {
    return absl::c_any_of(f.stmts, [&](const clang::Stmt *absl_nonnull s) {
      const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
      const clang::FunctionDecl *callee = CalleeOf(s);
      if (call == nullptr || program.Ours(callee) != nullptr) {
        return callee != nullptr && waiting.Sends(NameOf(callee));
      }
      std::string name = CalledBy(*call);
      return waiting.Sends(name) ||
             (callee != nullptr && lockers.Has(*callee)) ||
             ((callee == nullptr || LockCallOf(name) == nullptr) &&
              MayLock(*call));
    });
  };
  ReplyFunctions locks(program, requests, opcodes, itself);
  Askers askers(program, requests, opcodes);
  Functions sends_or_locks;
  for (const auto &f : program.functions()) {
    if (LeadsTo(program, askers, *f, itself)) {
      sends_or_locks.insert(f.get());
    }
  }
  Sites sites = SitesOf(requests, opcodes);
  LocksKnown known = {.sites = &sites,
                      .sends_or_locks = &sends_or_locks,
                      .locks = &locks,
                      .waiting = &waiting,
                      .askers = &askers,
                      .lockers = &lockers};
  std::vector<std::string> rows;
  for (const FuseFunction *absl_nonnull f :
       Roots(program, askers, /*called_only=*/false)) {
    if (sends_or_locks.contains(f)) {
      AddRows(kernel, *f, known, rows);
    }
  }
  absl::c_sort(rows);
  return rows;
}

}  // namespace dcfs

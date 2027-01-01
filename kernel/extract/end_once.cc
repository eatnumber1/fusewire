// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/end_once.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/btree_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "kernel/extract/end_excused.h"
#include "kernel/extract/end_gate.h"
#include "kernel/extract/end_open.h"
#include "kernel/extract/end_runner.h"
#include "kernel/extract/end_steady.h"
#include "kernel/extract/end_unproved.h"
#include "kernel/extract/kernel_functions.h"
#include "kernel/extract/outside_slots.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"

namespace dcfs {
namespace {

// The counts of references of `rows`, as `fuse_file.count`.
absl::btree_set<std::string> CountsOf(std::span<const std::string> rows) {
  absl::btree_set<std::string> counts;
  constexpr std::string_view kCount = " | count=";
  for (std::string_view row : rows) {
    size_t at = row.find(kCount);
    if (at != std::string_view::npos && absl::StrContains(row, " counted ")) {
      std::string_view rest = row.substr(at + kCount.size());
      counts.emplace(rest.substr(0, rest.find(' ')));
    }
  }
  return counts;
}

}  // namespace

std::vector<std::string> EndOnceRows(std::string_view kernel,
                                     std::span<clang::ASTContext *const> units,
                                     std::string_view root,
                                     std::span<const std::string> prior_rows,
                                     std::span<clang::ASTContext *const>
                                         callers,
                                     std::span<clang::ASTContext *const>
                                         bodies,
                                     const UnprovedFacts &unproved) {
  std::vector<KernelFunction> known(KernelFunctions().begin(),
                                    KernelFunctions().end());
  known.insert(known.end(), unproved.functions.begin(),
               unproved.functions.end());
  FuseProgram prog(units, root, FuseProgram::kFuseFiles, known, bodies);
  FuseProgram outside(callers, root, kIomapFiles, known);
  TrackedTypes types = EndTypes(units);
  EndGate gate = CheckEndUses(prog, outside, types);
  EndRuns runs;
  if (gate.finished.has_value()) {
    runs = RunEnds(prog, outside, types, CountsOf(prior_rows), *gate.finished,
                   gate.error_calls, unproved, gate.overlapped);
  } else {
    gate.refusals.insert({"fs/fuse", "FR_FINISHED is not used"});
  }
  if (gate.callers_of_end.empty()) {
    gate.refusals.insert({"fs/fuse", "no function calls fuse_args.end"});
  }
  if (!gate.attaches) {
    gate.refusals.insert(
        {"fs/fuse", "no function attaches arguments to a request"});
  }
  gate.refusals.merge(runs.refusals);
  gate.refusals.merge(PartsGivenAway(prog, unproved.keeps_to_part));
  ExcuseSyncInit(kernel, prog, gate.refusals);
  if (std::optional<std::string> open =
          OpenOn32Bits(kernel, units, gate.refusals)) {
    return {*std::move(open)};
  }
  std::vector<std::string> rows;
  absl::btree_set<std::string> refused;
  for (const auto &[where, why] : gate.refusals) {
    refused.insert(where);
    rows.push_back(absl::StrCat(kernel, " ", where,
                                " not derived: request `end`: ", why));
  }
  for (const std::string &where : gate.callers_of_end) {
    if (!refused.contains(where)) {
      rows.push_back(absl::StrCat(kernel, " end ", where,
                                  " | at most once, by atomic FR_FINISHED"));
    }
  }
  for (const auto &[where, may_run] : runs.senders) {
    if (!refused.contains(where)) {
      rows.push_back(absl::StrCat(
          kernel, " end ", where, " | at most once; ",
          may_run ? "may run when it returns an error" : "never when it fails"));
    }
  }
  return rows;
}

}  // namespace dcfs

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/refusers.h"

#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "clang/AST/ASTContext.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"

namespace dcfs {
namespace {

// What `part`, one of an END, says that somebody may do; empty where it says no
// such thing. Who is given an error is given it by the function of the row.
std::string_view MayIn(std::string_view part) {
  for (std::string_view words :
       {"may be bad", "may have an error", "may be aborted"}) {
    if (absl::EndsWith(part, words)) {
      return words;
    }
  }
  return absl::EndsWith(part, " calls may refuse too")
             ? part.substr(part.find("what "))
             : "";
}

// Each that a row of `rows` says.
absl::btree_set<std::string_view> MayIn(std::span<const std::string> rows) {
  absl::btree_set<std::string_view> all;
  for (std::string_view row : rows) {
    for (std::string_view field : absl::StrSplit(row, " | ")) {
      for (std::string_view part : absl::StrSplit(field, ", and ")) {
        all.insert(MayIn(part));
      }
    }
  }
  all.erase("");
  return all;
}

}  // namespace

std::vector<std::string> RefusersRows(std::string_view kernel,
                                      std::span<clang::ASTContext *const> units,
                                      std::string_view root,
                                      std::span<const std::string> rows) {
  FuseProgram program(units, root);
  ErrorNames errors(units);
  absl::btree_map<std::string, Refusers> known =
      AllPaths(program, errors).WhoRefuses();
  std::vector<std::string> out;
  for (std::string_view what : MayIn(rows)) {
    if (!known.contains(what)) {
      out.push_back(absl::StrCat(kernel, " refusers ", what,
                                 " not derived: no function of fs/fuse does"));
    }
  }
  for (const auto &[what, who] : known) {
    std::string row = absl::StrCat(kernel, " refusers ", what, " | ",
                                   absl::StrJoin(who.refuse, ", "));
    if (who.is_by_pointer) {
      absl::StrAppend(&row, " | not ", absl::StrJoin(who.do_not, ", "));
    }
    out.push_back(std::move(row));
  }
  return out;
}

}  // namespace dcfs

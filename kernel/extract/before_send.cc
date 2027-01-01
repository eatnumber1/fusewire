// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/before_send.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/answers.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"
#include "kernel/extract/refusals.h"
#include "kernel/extract/table.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::Stmt;
using Functions = absl::flat_hash_set<const FuseFunction *>;

// The name of the request of a function that sends whatever it is given.
constexpr std::string_view kAny = "any";

// A request as its row has it.
struct Site {
  std::string where = {};   // the FILE:FUNC that makes it
  std::string number = {};  // the Nth of that
  std::string via = {};     // the function that it sends it by
  // The FILE:FUNC that gives its opcode, by its Nth call, if one does.
  std::string caller = {};
  size_t call = 0;
  std::string opcode = {};
};

// The request that `row` is of; none of one that is built by hand, which is
// made as the server reads it, of one that is never sent (kUnsent, table.h),
// and of another row.
absl::StatusOr<std::optional<Site>> SiteOf(
    std::string_view row, const absl::btree_map<int64_t, std::string> &names) {
  std::vector<std::string_view> fields = absl::StrSplit(row, " | ");
  std::vector<std::string_view> words = absl::StrSplit(fields[0], ' ');
  constexpr size_t kWords = 3;  // KERNEL FILE:FUNC#N derived
  if (words.size() != kWords || words[2] != "derived" ||
      absl::StrContains(row, " | header=")) {
    return std::nullopt;
  }
  ASSIGN_OR_RETURN(std::optional<OpField> op, OpFieldOf(row));
  if (!op.has_value()) {
    return std::nullopt;
  }
  auto name = names.find(op->value);
  Site site = {.opcode = name == names.end() ? op->text : name->second};
  std::tie(site.where, site.number) =
      std::pair<std::string, std::string>(absl::StrSplit(words[1], '#'));
  for (std::string_view field : fields) {
    if (absl::ConsumePrefix(&field, "via=")) {
      site.via = field;
    } else if (absl::ConsumePrefix(&field, "caller=")) {
      std::pair<std::string, std::string_view> by = absl::StrSplit(field, '#');
      site.caller = by.first;
      if (!absl::SimpleAtoi(by.second, &site.call)) {
        return FailedPreconditionErrorBuilder()
               << "which call of " << site.caller << " is it in: " << row;
      }
    }
  }
  return site;
}

// Why nobody can say which of its calls makes a request of which opcode, for a
// function that has some of `sites`; empty where each is known.
std::string WhyNotKnown(const std::vector<Site> &sites) {
  absl::btree_map<std::pair<std::string, std::string>, const Site *> first;
  for (const Site &site : sites) {
    const Site &other =
        *first.try_emplace({site.where, site.via}, &site).first->second;
    if (other.number != site.number && other.opcode != site.opcode) {
      return absl::StrCat("which call of ", site.via, " in ", site.where,
                          " sends ", site.opcode, ", and which ", other.opcode,
                          "?");
    }
  }
  return "";
}

// The steps of each function at which it may send a request of one opcode.
using Steps = absl::flat_hash_map<const FuseFunction *,
                                  absl::flat_hash_set<const Stmt *>>;

// The functions of fs/fuse, and the calls of a name between them.
class Calls {
 public:
  explicit Calls(const FuseProgram &program) {
    for (const auto &f : program.functions()) {
      Called &called = calls_[f.get()];
      callers_.try_emplace(f.get());
      for (const Stmt *absl_nonnull s : f->stmts) {
        if (const FuseFunction *callee = program.Ours(CalleeOf(s))) {
          called.emplace_back(s, callee);
          callers_[callee].emplace_back(s, f.get());
        }
      }
    }
  }

  // `from`, and what they lead to by none of `but`.
  Functions LedToBy(Functions from, const Functions &but) const {
    std::vector<const FuseFunction *> work(from.begin(), from.end());
    while (!work.empty()) {
      const FuseFunction *f = work.back();
      work.pop_back();
      for (const auto &[call, callee] : calls_.at(f)) {
        if (!but.contains(callee) && from.insert(callee).second) {
          work.push_back(callee);
        }
      }
    }
    return from;
  }

  // The `n`th call of `callee` in `f`, from 1.
  const Stmt *absl_nullable Nth(const FuseFunction &f, std::string_view callee,
                                size_t n) const {
    for (const auto &[call, called] : calls_.at(&f)) {
      if (called->where == callee && --n == 0) {
        return call;
      }
    }
    return nullptr;
  }

  // Adds to `steps` each call of `to`, and of what leads to such a call, in
  // the functions that `may` says.
  void AddLeading(Functions to,
                  absl::FunctionRef<bool(const FuseFunction &)> may,
                  Steps &steps) const {
    std::vector<const FuseFunction *> work(to.begin(), to.end());
    while (!work.empty()) {
      const FuseFunction *callee = work.back();
      work.pop_back();
      for (const auto &[call, f] : callers_.at(callee)) {
        if (!may(*f)) {
          continue;
        }
        steps[f].insert(call);
        if (to.insert(f).second) {
          work.push_back(f);
        }
      }
    }
  }

 private:
  using Called = std::vector<std::pair<const Stmt *, const FuseFunction *>>;

  absl::flat_hash_map<const FuseFunction *, Called> calls_;
  // The calls of each, and who has them.
  absl::flat_hash_map<const FuseFunction *, Called> callers_;
};

// ` | if `X` | returns A or B`.
std::string SideText(const GivenUp &side, const ASTContext &context,
                     const ErrorNames &errors) {
  std::string when = absl::StrCat(
      side.holds ? " | if " : " | unless ",
      side.asks == nullptr ? "an asm goto" : WrittenAs(*side.asks, context));
  if (side.is_switch) {
    absl::StrAppend(&when, " is ",
                    side.of == nullptr
                        ? "no case"
                        : WrittenAs(*side.of->getLHS(), context));
  }
  std::vector<std::string> values;
  for (int64_t n : side.returns) {
    values.push_back(errors.TextOf(n));
  }
  values.insert(values.end(), side.gives.begin(), side.gives.end());
  return absl::StrCat(
      when, " | returns ",
      values.empty() ? "nothing" : absl::StrJoin(values, " or "));
}

class BeforeSend {
 public:
  BeforeSend(std::string_view kernel, const FuseProgram &program,
             const ErrorNames &errors)
      : kernel_(kernel),
        program_(program),
        errors_(errors),
        calls_(program),
        paths_(program, errors) {
    for (const auto &f : program.functions()) {
      by_name_[f->where].push_back(f.get());
    }
  }

  // Adds the rows of the functions that may send one of `sites`, all of
  // `opcode`. Gives the one of them whose call is not there; null for none.
  const Site *absl_nullable Add(std::string_view opcode,
                                const std::vector<Site> &sites) {
    Steps steps;
    Functions first;
    for (const Site &site : sites) {
      bool found = AddMakers(site, steps, first);
      bool called = site.caller.empty();
      // Another call of the same may give another opcode.
      for (const FuseFunction *absl_nonnull f : by_name_[site.caller]) {
        if (const Stmt *call = calls_.Nth(*f, site.where, site.call)) {
          steps[f].insert(call);
          first.insert(f);
          called = true;
        }
      }
      if (!found || !called) {
        return &site;
      }
    }
    calls_.AddLeading(
        std::move(first), [](const FuseFunction &) { return true; }, steps);
    AddRows(opcode, steps);
    return nullptr;
  }

  // Adds the rows of the functions that the requests of Add are sent by, each
  // of which sends what it is given.
  void AddSenders() {
    Steps steps;
    Functions first;
    Functions senders = calls_.LedToBy(senders_, makers_);
    for (const FuseFunction *absl_nonnull f : senders) {
      for (const Stmt *absl_nonnull s : f->stmts) {
        const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
        if (call != nullptr && HandsOnARequest(*call)) {
          steps[f].insert(s);
          first.insert(f);
        }
      }
    }
    calls_.AddLeading(
        std::move(first),
        [&](const FuseFunction &f) { return senders.contains(&f); }, steps);
    AddRows(kAny, steps);
  }

  // With what this architecture gives each name that they have.
  std::vector<std::string> Rows() && {
    absl::btree_set<std::string> rows;
    for (const auto &[side, opcodes] : sides_) {
      rows.insert(absl::StrCat(kernel_, " ", side.first, " before ",
                               absl::StrJoin(opcodes, ","), side.second));
    }
    errors_.AddNamed(rows, values_);
    for (const auto &[name, value] : values_) {
      rows.insert(absl::StrCat(kernel_, " value ", name, " | ", value));
    }
    return {rows.begin(), rows.end()};
  }

 private:
  // Adds the functions that make `site`, to `first` where no other gives its
  // opcode; whether one of them has the call that sends it.
  bool AddMakers(const Site &site, Steps &steps, Functions &first) {
    bool found = false;
    for (const FuseFunction *absl_nonnull f : by_name_[site.where]) {
      makers_.insert(f);
      if (AddSends(*f, site.via, steps)) {
        found = true;
      }
      if (site.caller.empty()) {
        first.insert(f);
      }
    }
    return found;
  }

  // Adds the calls of `via` in `f`; whether there is one.
  bool AddSends(const FuseFunction &f, std::string_view via, Steps &steps) {
    bool found = false;
    for (const Stmt *absl_nonnull s : f.stmts) {
      const FuseFunction *callee = program_.Ours(CalleeOf(s));
      if (callee != nullptr && NameOf(callee->decl) == via) {
        steps[&f].insert(s);
        senders_.insert(callee);
        found = true;
      }
    }
    return found;
  }

  void AddRows(std::string_view opcode, const Steps &steps) {
    for (const auto &[f, at] : steps) {
      const ASTContext &context = f->decl->getASTContext();
      for (const GivenUp &side : GivenUpBefore(*f, paths_.Of(*f), at)) {
        sides_[{f->where, SideText(side, context, errors_)}].emplace(opcode);
        if (side.asks != nullptr) {
          AddValues(*side.asks, context, values_);
        }
        if (side.of != nullptr) {
          AddValues(*side.of->getLHS(), context, values_);
        }
      }
    }
  }

  std::string_view kernel_;
  const FuseProgram &program_;
  const ErrorNames &errors_;
  Calls calls_;
  AllPaths paths_;
  absl::flat_hash_map<std::string, std::vector<const FuseFunction *>> by_name_;
  Functions makers_;   // of a request
  Functions senders_;  // what those call to send it
  // The opcodes of each function and side that gives them up.
  absl::btree_map<std::pair<std::string, std::string>,
                  absl::btree_set<std::string>>
      sides_;
  Values values_;
};

}  // namespace

absl::StatusOr<std::vector<std::string>> BeforeSendRows(
    std::string_view kernel, std::span<ASTContext *const> units,
    std::string_view root, std::span<const std::string> requests,
    std::span<const Opcode> opcodes) {
  absl::btree_map<int64_t, std::string> names;
  for (const Opcode &opcode : opcodes) {
    names.emplace(opcode.value, opcode.name);
  }
  std::vector<Site> all;
  absl::btree_map<std::string, std::vector<Site>> sites;
  for (const std::string &row : requests) {
    ASSIGN_OR_RETURN(std::optional<Site> site, SiteOf(row, names));
    if (site.has_value()) {
      sites[site->opcode].push_back(*site);
      all.push_back(*std::move(site));
    }
  }
  if (std::string why = WhyNotKnown(all); !why.empty()) {
    return FailedPreconditionErrorBuilder() << kernel << ": " << why;
  }
  FuseProgram program(units, root);
  ErrorNames errors(units);
  BeforeSend before(kernel, program, errors);
  for (const auto &[opcode, of] : sites) {
    if (const Site *lost = before.Add(opcode, of)) {
      return FailedPreconditionErrorBuilder()
             << kernel << ": where does " << lost->where << " send by "
             << lost->via << "?";
    }
  }
  before.AddSenders();
  return std::move(before).Rows();
}

}  // namespace dcfs

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/enosys.h"

#include <array>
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
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/Lex/Lexer.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/reply_runner.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"

// What is taken for granted of the kernel, and of no function of fs/fuse:
// - no function outside fs/fuse returns ENOSYS, so that a number which is not
//   known is not that. A comparison of what others may have stored, once a
//   request was sent, is refused, and so is one that no answer came to;
// - what reply_runner.cc does.
// Another thread may set a field between two looks at it: each look is one of
// its own. Once an ENOSYS set one it stays, but for the functions that a row
// says set it too: of those the reader has to know when they run.

namespace dcfs {
namespace {

using clang::BinaryOperator;
using clang::CallExpr;
using clang::Expr;
using clang::Stmt;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;
using Names = absl::btree_set<std::string>;
// Each field of the connection that an ENOSYS sets, and what to; none of the
// two values of a bit where that is no constant.
using Fields = absl::btree_map<std::string, int64_t>;

// What a base is (PathBase::field), before the name of a field of the
// connection: what a look at it gave.
constexpr std::string_view kLook = "a look at ";
// What a number, which may be below 0, is that others may have stored: an
// answer too.
constexpr std::string_view kStored = "what others stored";

// ---- What a path did, as the first word of what it notes ----

// What it learned of a field: `is FIELD=0`.
constexpr std::string_view kIs = "is ";
// The request that was answered with ENOSYS last: `last FUSE_X`.
constexpr std::string_view kLast = "last ";
// And what came after each: a field that was set, a request that was sent.
constexpr std::string_view kSet = "set ";
constexpr std::string_view kThen = "then ";
// What it returned, where it sent nothing after the ENOSYS.
constexpr std::string_view kReturned = "returned ";
// A request that was sent, and what the path had learned of the fields:
// `sent FUSE_X: FIELD=0, FIELD=1`.
constexpr std::string_view kSent = "sent ";
constexpr std::string_view kOther = "goes on";
// A request whose opcode is not known where the function is run by itself.
constexpr std::string_view kUnknown = "?";

// The functions that make a pointer of an error, and an error of one.
constexpr std::array<std::string_view, 4> kOfErrors = {
    "ERR_PTR", "PTR_ERR", "ERR_CAST", "PTR_ERR_OR_ZERO"};

// What the notes in `log` of the kind `of` say.
std::vector<std::string> Said(const PathLog &log, std::string_view of) {
  std::vector<std::string> said;
  for (std::string_view one : log) {
    if (absl::ConsumePrefix(&one, of)) {
      said.emplace_back(one);
    }
  }
  return said;
}

// ---- The functions ----

// -ENOSYS, where `s` asks whether something is that, or is not; else 0.
int64_t EnosysIn(const Stmt *absl_nonnull s, const clang::ASTContext &context,
                 const ErrorNames &errors) {
  const auto *asks = llvm::dyn_cast<BinaryOperator>(s);
  if (asks == nullptr || !asks->isEqualityOp()) {
    return 0;
  }
  int64_t n = ConstantOf(asks->getRHS(), context).value_or(0);
  return errors.TextOf(n) == "-ENOSYS" ? n : 0;
}

// The comparisons of `f` that do.
std::vector<const BinaryOperator *> AsksOf(const FuseFunction &f,
                                           const ErrorNames &errors) {
  std::vector<const BinaryOperator *> asks;
  for (const Stmt *s : f.stmts) {
    if (EnosysIn(s, f.decl->getASTContext(), errors) != 0) {
      asks.push_back(llvm::cast<BinaryOperator>(s));
    }
  }
  return asks;
}

// Whether `s` is the number that ENOSYS stands for.
bool IsEnosys(const Stmt *absl_nonnull s, const clang::ASTContext &context) {
  return llvm::isa<clang::IntegerLiteral>(s) && s->getBeginLoc().isMacroID() &&
         clang::Lexer::getImmediateMacroName(s->getBeginLoc(),
                                             context.getSourceManager(),
                                             context.getLangOpts()) == "ENOSYS";
}

// Adds what `value`, which is returned or stored, is, where that is a number.
void AddNumbers(const Expr *absl_nullable value,
                const clang::ASTContext &context,
                absl::flat_hash_set<const Stmt *> &numbers) {
  std::vector<const Expr *> values = {value};
  while (!values.empty()) {
    const Expr *one = values.back();
    values.pop_back();
    if (one == nullptr) {
      continue;
    }
    one = one->IgnoreParenCasts();
    if (const auto *comma = llvm::dyn_cast<BinaryOperator>(one);
        comma != nullptr && comma->getOpcode() == clang::BO_Comma) {
      values.push_back(comma->getRHS());
    } else if (const auto *either =
                   llvm::dyn_cast<clang::ConditionalOperator>(one)) {
      values.push_back(either->getTrueExpr());
      values.push_back(either->getFalseExpr());
    } else if (ConstantOf(one, context).has_value()) {
      Statements parts;
      parts.TraverseStmt(one);
      numbers.insert(parts.all.begin(), parts.all.end());
    }
  }
}

// Where `f` names ENOSYS, but as what it returns or stores, or in one of the
// comparisons `asks`; null for nowhere.
const Stmt *absl_nullable StrayEnosys(
    const FuseFunction &f, std::span<const BinaryOperator *const> asks) {
  const clang::ASTContext &context = f.decl->getASTContext();
  absl::flat_hash_set<const Stmt *> known;
  for (const BinaryOperator *one : asks) {
    AddNumbers(one->getRHS(), context, known);
  }
  for (const Stmt *s : f.stmts) {
    if (const auto *returns = llvm::dyn_cast<clang::ReturnStmt>(s)) {
      AddNumbers(returns->getRetValue(), context, known);
    } else if (const BinaryOperator *store = AssignmentOf(s)) {
      AddNumbers(store->getRHS(), context, known);
    } else if (const auto *declares = llvm::dyn_cast<clang::DeclStmt>(s)) {
      for (const clang::Decl *d : declares->decls()) {
        if (const auto *var = llvm::dyn_cast<clang::VarDecl>(d)) {
          AddNumbers(var->getInit(), context, known);
        }
      }
    }
  }
  auto stray = absl::c_find_if(f.stmts, [&](const Stmt *absl_nonnull s) {
    return IsEnosys(s, context) && !known.contains(s);
  });
  return stray == f.stmts.end() ? nullptr : *stray;
}

// Whether `name` is a field of the connection, or of what it has the requests
// in.
bool IsOfConnection(std::string_view name) {
  return absl::StartsWith(name, "fuse_conn.") ||
         absl::StartsWith(name, "fuse_chan.");
}

// Whether `name` is a field that the daemon writes in an answer, and gives an
// error in.
bool IsWritten(std::string_view name) {
  return name == "fuse_out_header.error" || name == "fuse_ioctl_out.result";
}

// Whether `condition` holds only where `asks`, a part of it, does.
bool Needs(const Expr *absl_nonnull condition, const BinaryOperator &asks) {
  std::vector<const Expr *> parts = {condition};
  while (!parts.empty()) {
    const Expr *part = parts.back()->IgnoreParenImpCasts();
    parts.pop_back();
    if (part == &asks) {
      return true;
    }
    const auto *both = llvm::dyn_cast<BinaryOperator>(part);
    if (both != nullptr && both->getOpcode() == clang::BO_LAnd) {
      parts.push_back(both->getLHS());
      parts.push_back(both->getRHS());
    }
  }
  return false;
}

// The statements of `f` that are run only where `asks` says that it is ENOSYS;
// none where no `if` needs that.
std::vector<const Stmt *> ThenOf(const FuseFunction &f,
                                 const BinaryOperator &asks) {
  if (asks.getOpcode() != clang::BO_EQ) {
    return {};
  }
  for (const Stmt *s : f.stmts) {
    const auto *branch = llvm::dyn_cast<clang::IfStmt>(s);
    if (branch != nullptr && Needs(branch->getCond(), asks)) {
      Statements then;
      then.TraverseStmt(branch->getThen());
      return then.all;
    }
  }
  return {};
}

// The function that a row of a request says asks for `opcode` in it: the one
// that calls it, where the opcode is what that gives; empty for another.
std::string AskerIn(std::string_view row, std::string_view opcode) {
  std::vector<std::string_view> parts = absl::StrSplit(row, " | ");
  if (!absl::c_any_of(parts, [&](std::string_view part) {
        return absl::StartsWith(part, "op=") &&
               absl::EndsWith(part, absl::StrCat("[", opcode, "]"));
      })) {
    return "";
  }
  std::string_view where = parts.front();
  where.remove_prefix(where.find(' ') + 1);
  for (std::string_view part : parts) {
    if (absl::ConsumePrefix(&part, "caller=")) {
      where = part;
    }
  }
  return std::string(where.substr(0, where.find('#')));
}

// ---- The paths ----

class EnosysRunner : public ReplyRunner {
 public:
  EnosysRunner(const ReplyFunctions &known, const Fields &fields,
               int64_t enosys)
      : ReplyRunner(known, /*reply=*/false), fields_(fields), enosys_(enosys) {}

  // The requests that each comparison was asked of, which had that answer.
  const absl::btree_map<const Stmt *, Names> &asked() const { return asked_; }

 protected:
  std::optional<Val> Loaded(State &s, const Val & /*address*/,
                            std::string_view name) override {
    auto field = fields_.find(name);
    if (field == fields_.end()) {
      return std::nullopt;
    }
    // What an ENOSYS set stays, whoever had it.
    std::string set = absl::StrCat(name, "=", field->second);
    PathLog log = LogOf(s);
    if (log.contains(absl::StrCat(kIs, set)) ||
        absl::c_any_of(Said(log, kSet), [&](std::string_view one) {
          return absl::EndsWith(one, absl::StrCat(": ", set));
        })) {
      return Val::Int(field->second);
    }
    return s.New({.field = absl::StrCat(kLook, name)});
  }
  Val Load(State &s, const Val &address,
           const Expr *absl_nonnull lvalue) override;
  bool Stored(State &s, const Val &address, const Val &v,
              const Expr *absl_nonnull lvalue, std::string_view name) override;
  // Of what a function that it calls sends, the rows of requests say who does.
  bool MustKnowRequest() const override { return running_.size() == 1; }
  std::optional<Outcomes> Answered(State &s, const ReplyRequest &request,
                                   const CallExpr *absl_nonnull call,
                                   const std::vector<Val> &given) override;
  std::optional<Outcomes> Named(State &s, std::string_view name,
                                const CallExpr *absl_nonnull call,
                                const std::vector<Val> &given) override;
  Val Computed(State &s, const BinaryOperator *absl_nonnull e, const Val &v,
               const Val &left, const Val &right) override;
  void Learned(State &s, const Val &v, bool nonzero) override;
  void Returned(State &s, const Val &returned) override;

 private:
  const Fields &fields_;
  int64_t enosys_;
  absl::btree_map<const Stmt *, Names> asked_;
};

Val EnosysRunner::Load(State &s, const Val &address,
                       const Expr *absl_nonnull lvalue) {
  bool held = address.kind == Kind::kPointer &&
              s.Held({address.base, address.n}, WidthOf(lvalue, Context()))
                      .value_or(Val{})
                      .kind != Kind::kAny;
  Val v = ReplyRunner::Load(s, address, lvalue);
  if (!held && lvalue->getType()->isSignedIntegerType() &&
      v.kind == Kind::kPointer && SaidOf(s, v).empty()) {
    s.bases.at(v.base).field = kStored;
  }
  return v;
}

bool EnosysRunner::Stored(State &s, const Val & /*address*/, const Val &v,
                          const Expr *absl_nonnull /*lvalue*/,
                          std::string_view name) {
  if (!fields_.contains(name)) {
    return false;
  }
  std::vector<std::string> last = Said(LogOf(s), kLast);
  if (last.empty() || v.kind != Kind::kInt || (v.n != 0 && v.n != 1)) {
    Refuse(absl::StrCat("it sets `", name, "`, and no ENOSYS says to what"));
    return false;
  }
  Note(s, absl::StrCat(kSet, last.front(), ": ", name, "=", v.n));
  return false;
}

std::optional<EnosysRunner::Outcomes> EnosysRunner::Answered(
    State &s, const ReplyRequest &request,
    const CallExpr *absl_nonnull /*call*/, const std::vector<Val> &given) {
  std::string_view opcode = known().OpcodeOf(request.Held(s, "opcode"));
  if (opcode.empty()) {
    opcode = kUnknown;
  }
  PathLog log = LogOf(s);
  if (opcode != kUnknown || MustKnowRequest()) {
    Note(s, absl::StrCat(kSent, opcode, ": ",
                         absl::StrJoin(Said(log, kIs), ", ")));
  }
  std::vector<std::string> last = Said(log, kLast);
  if (!last.empty()) {
    Note(s, absl::StrCat(kThen, last.front(), ": ", opcode));
  }
  GiveOthers(s, given);
  State answered = s;
  Val returned = answered.New();
  Outcomes out = One(std::move(answered), returned);
  log = LogOf(s);
  if (!last.empty()) {
    log.erase(absl::StrCat(kLast, last.front()));
  }
  log.insert(absl::StrCat(kLast, opcode));
  SetLog(s, log);
  out.push_back({.state = std::move(s), .returned = Val::Int(-enosys_)});
  return out;
}

std::optional<EnosysRunner::Outcomes> EnosysRunner::Named(
    State &s, std::string_view name, const CallExpr *absl_nonnull /*call*/,
    const std::vector<Val> &given) {
  // The number of an error stays what it is in a pointer.
  return absl::c_linear_search(kOfErrors, name) &&
                 given.front().kind == Kind::kInt
             ? std::optional(One(std::move(s), given.front()))
             : std::nullopt;
}

Val EnosysRunner::Computed(State &s, const BinaryOperator *absl_nonnull e,
                           const Val &v, const Val &left, const Val &right) {
  if (!e->isEqualityOp() || right.kind != Kind::kInt || right.n != -enosys_) {
    return ReplyRunner::Computed(s, e, v, left, right);
  }
  if (SaidOf(s, left) == kStored && !Said(LogOf(s), kSent).empty() &&
      !IsWritten(NameOfLvalue(e->getLHS()->IgnoreParenImpCasts()))) {
    Refuse("it asks for ENOSYS what others may have stored");
  }
  bool is = left.kind == Kind::kInt && left.n == -enosys_;
  if (is) {
    for (std::string &last : Said(LogOf(s), kLast)) {
      asked_[e].insert(std::move(last));
    }
  }
  return Val::Int(is == (e->getOpcode() == clang::BO_EQ) ? 1 : 0);
}

void EnosysRunner::Learned(State &s, const Val &v, bool nonzero) {
  ReplyRunner::Learned(s, v, nonzero);
  std::string_view field = SaidOf(s, v);
  if (absl::ConsumePrefix(&field, kLook)) {
    Note(s, absl::StrCat(kIs, field, "=", nonzero != v.negated ? 1 : 0));
  }
}

void EnosysRunner::Returned(State &s, const Val &returned) {
  Val v = s.Truth(returned) == false ? Val::Int(0) : returned;
  Note(s, absl::StrCat(kReturned,
                       v.kind == Kind::kInt ? absl::StrCat(v.n) : kOther));
}

// ---- The rows ----

std::string Refusal(std::string_view kernel, const FuseFunction &f,
                    std::string_view why) {
  return absl::StrCat(kernel, " ", f.where,
                      " not derived: what it does after an ENOSYS: ", why);
}

// What paths come to: the requests that they send, or else what they return.
struct Then {
  Names sends = {};
  Names returns = {};

  std::string Text(const ErrorNames &errors) const {
    std::vector<std::string> all;
    if (!sends.empty()) {
      all.push_back(absl::StrCat("sends ", absl::StrJoin(sends, " or ")));
    }
    Names constants;
    for (const std::string &each : returns) {
      int64_t n = 0;
      if (absl::SimpleAtoi(each, &n)) {
        constants.insert(errors.TextOf(n));
      }
    }
    if (!constants.empty()) {
      all.push_back(absl::StrCat("returns ", absl::StrJoin(constants, " or ")));
    }
    if (returns.contains(kOther)) {
      all.emplace_back(kOther);
    }
    return absl::StrJoin(all, ", or ");
  }
};

// Adds what the path `log` came to: `sends` is what it sent of late.
void Add(const PathLog &log, std::vector<std::string> sends, Then &then) {
  if (sends.empty()) {
    for (std::string &one : Said(log, kReturned)) {
      then.returns.insert(std::move(one));
    }
  }
  then.sends.insert(sends.begin(), sends.end());
}

// What each path of a function says of one request that it asks.
class OfRequest {
 public:
  OfRequest(const absl::btree_set<Fate> &fates, std::string opcode)
      : opcode_(std::move(opcode)) {
    for (const Fate &fate : fates) {
      logs_.emplace_back(fate.log.begin(), fate.log.end());
    }
  }

  // The fields that the paths set once ENOSYS was the answer, one each; none
  // where no path sets one, and nothing where only some do, or one sets more.
  std::optional<Names> Sets() const {
    Names sets;
    bool none = false;
    for (const PathLog &log : logs_) {
      if (!Had(log)) {
        continue;
      }
      std::vector<std::string> here =
          Said(log, absl::StrCat(kSet, opcode_, ": "));
      if (here.size() > 1) {
        return std::nullopt;
      }
      none = none || here.empty();
      sets.insert(here.begin(), here.end());
    }
    return none && !sets.empty() ? std::nullopt : std::optional(sets);
  }

  // What comes after the ENOSYS.
  Then After() const {
    Then then;
    for (const PathLog &log : logs_) {
      if (Had(log)) {
        Add(log, Said(log, absl::StrCat(kThen, opcode_, ": ")), then);
      }
    }
    return then;
  }

  // Adds what comes once `field`, as `FIELD=1`, says that there was one.
  void AddLater(std::string_view field, Then &then) const {
    for (const PathLog &log : logs_) {
      std::vector<std::string> is = Said(log, kIs);
      if (Had(log) || !absl::c_linear_search(is, field) ||
          absl::c_linear_search(is, Not(field))) {
        continue;
      }
      std::vector<std::string> sends;
      for (std::string_view sent : Said(log, kSent)) {
        std::pair<std::string_view, std::string_view> parts =
            absl::StrSplit(sent, absl::MaxSplits(": ", 1));
        if (absl::StrContains(parts.second, field)) {
          sends.emplace_back(parts.first);
        }
      }
      Add(log, std::move(sends), then);
    }
  }

  // Whether each path that sends the request saw that `field` does not say so.
  bool IsAskedFirst(std::string_view field) const {
    return absl::c_all_of(logs_, [&](const PathLog &log) {
      // One that is not known may be of any.
      bool other = !Said(log, absl::StrCat(kSent, kUnknown, ": ")).empty();
      return !other &&
             absl::c_all_of(Said(log, absl::StrCat(kSent, opcode_, ": ")),
                            [&](std::string_view learned) {
                              std::vector<std::string_view> all =
                                  absl::StrSplit(learned, ", ");
                              return absl::c_linear_search(all, Not(field));
                            });
    });
  }

 private:
  // Whether the path `log` had ENOSYS for it.
  bool Had(const PathLog &log) const {
    return log.contains(absl::StrCat(kLast, opcode_)) ||
           !Said(log, absl::StrCat(kThen, opcode_, ": ")).empty();
  }
  static std::string Not(std::string_view field) {
    std::string opposite(field);
    opposite.back() = opposite.back() == '0' ? '1' : '0';
    return opposite;
  }

  std::string opcode_;
  std::vector<PathLog> logs_;
};

class EnosysTable {
 public:
  EnosysTable(std::string_view kernel, const FuseProgram &program,
              std::span<const std::string> requests,
              std::span<const Opcode> opcodes, const ErrorNames &errors)
      : kernel_(kernel),
        program_(program),
        requests_(requests),
        opcodes_(opcodes),
        errors_(errors),
        askers_(program, requests, opcodes),
        known_(program, requests, opcodes,
               [&](const FuseFunction &f) { return IsAsker(f); }) {
    for (const auto &f : program.functions()) {
      if (AsksOf(*f, errors).empty()) {
        continue;
      }
      for (const Stmt *s : f->stmts) {
        const BinaryOperator *store = AssignmentOf(s);
        std::string name = NameStoredIn(s);
        if (store != nullptr && IsOfConnection(name)) {
          fields_.emplace(std::move(name),
                          ConstantOf(store->getRHS(), f->decl->getASTContext())
                              .value_or(-1));
        }
      }
    }
  }

  std::vector<std::string> Rows() const;

 private:
  // Whether `f` itself calls what a row says sends a request.
  bool IsAsker(const FuseFunction &f) const {
    return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
      const clang::FunctionDecl *callee = CalleeOf(s);
      return callee != nullptr &&
             absl::c_any_of(requests_, [&](std::string_view row) {
               return absl::StrContains(
                   row, absl::StrCat(" | via=", NameOf(callee), " | "));
             });
    });
  }
  // What `f` calls after an answer that `asks` says is ENOSYS, that changes a
  // field of the connection, and which; empty for none. A function that sends a
  // request has rows of its own.
  std::string ChangesAfter(const FuseFunction &f,
                           const BinaryOperator &asks) const;
  // The rows of `f`, which has the comparisons `all`; `opcodes` gets the
  // requests that they ask of.
  std::vector<std::string> RowsOf(const FuseFunction &f,
                                  std::span<const BinaryOperator *const> all,
                                  Names &opcodes) const;
  std::string Row(const FuseFunction &f, const EnosysRunner &runner,
                  const std::string &opcode) const;
  // The row of `asks`, which asks a field of what the daemon wrote for ENOSYS.
  std::string RowOfField(const FuseFunction &f,
                         const BinaryOperator &asks) const;
  // The functions that set the field `name` without an ENOSYS.
  Names SettersOf(std::string_view name) const;
  // The functions that name `where`.
  Names Naming(std::string_view where) const;
  // Whether a variable at file scope starts with the address of `where`.
  bool IsInTable(std::string_view where) const;
  // Those that send `opcode`, by a function that is not `f`, but `f`.
  Names OthersThatSend(std::string_view opcode, const FuseFunction &f) const;

  std::string kernel_;
  const FuseProgram &program_;
  std::span<const std::string> requests_;
  std::span<const Opcode> opcodes_;
  const ErrorNames &errors_;
  Askers askers_;
  ReplyFunctions known_;
  Fields fields_;
};

Names EnosysTable::SettersOf(std::string_view name) const {
  Names setters;
  for (const auto &f : program_.functions()) {
    if (AsksOf(*f, errors_).empty() &&
        absl::c_any_of(f->stmts, [&](const Stmt *absl_nonnull s) {
          return NameStoredIn(s) == name;
        })) {
      setters.insert(f->where);
    }
  }
  return setters;
}

// Whether `s` names the function `where`.
bool NamesFunction(const FuseProgram &program, const Stmt *absl_nonnull s,
                   std::string_view where) {
  const auto *name = llvm::dyn_cast<clang::DeclRefExpr>(s);
  const FuseFunction *ours = program.Ours(
      name == nullptr ? nullptr
                      : llvm::dyn_cast<clang::FunctionDecl>(name->getDecl()));
  return ours != nullptr && ours->where == where;
}

Names EnosysTable::Naming(std::string_view where) const {
  Names naming;
  for (const auto &f : program_.functions()) {
    if (absl::c_any_of(f->stmts, [&](const Stmt *absl_nonnull s) {
          return NamesFunction(program_, s, where);
        })) {
      naming.insert(f->where);
    }
  }
  return naming;
}

bool EnosysTable::IsInTable(std::string_view where) const {
  return absl::c_any_of(
      program_.variables(), [&](const clang::VarDecl *absl_nonnull var) {
        Statements parts;
        parts.TraverseStmt(var->getInit());
        return absl::c_any_of(parts.all, [&](const Stmt *absl_nonnull s) {
          return NamesFunction(program_, s, where);
        });
      });
}

Names EnosysTable::OthersThatSend(std::string_view opcode,
                                  const FuseFunction &f) const {
  Names others;
  for (std::string_view row : requests_) {
    std::string asker = AskerIn(row, opcode);
    if (asker.empty() || asker == f.where) {
      continue;
    }
    Names naming = Naming(asker);
    // One that nobody here calls is called from outside.
    if (naming.empty() || IsInTable(asker)) {
      others.insert(asker);
    }
    others.merge(naming);
  }
  others.erase(f.where);
  return others;
}

// The row of `f`, of ENOSYS as the answer to `opcode`.
std::string EnosysTable::Row(const FuseFunction &f, const EnosysRunner &runner,
                             const std::string &opcode) const {
  OfRequest paths(runner.fates(), opcode);
  std::optional<Names> sets = paths.Sets();
  if (!sets.has_value()) {
    return Refusal(kernel_, f,
                   absl::StrCat("paths differ in what they set for ", opcode));
  }
  std::string of =
      opcode == kUnknown ? absl::StrJoin(askers_.For(f.where), ",") : opcode;
  std::string start = absl::StrCat(kernel_, " enosys ", f.where, " | ", of);
  std::string then = absl::StrCat(" | then ", paths.After().Text(errors_));
  if (sets->empty()) {
    return absl::StrCat(start, " | sent again", then);
  }
  if (opcode == kUnknown) {
    return Refusal(kernel_, f,
                   absl::StrCat("it sets `", absl::StrJoin(*sets, "`, `"),
                                "` for a request that is not known"));
  }
  if (paths.After().sends.contains(opcode)) {
    return Refusal(kernel_, f,
                   absl::StrCat("it sends ", opcode, " again at once"));
  }
  Then later;
  Names setters;
  for (std::string_view field : *sets) {
    if (!paths.IsAskedFirst(field)) {
      return Refusal(kernel_, f,
                     absl::StrCat("it may send ", opcode,
                                  " again, and not have asked `", field, "`"));
    }
    paths.AddLater(field, later);
    setters.merge(SettersOf(field.substr(0, field.find('='))));
  }
  if (Names others = OthersThatSend(opcode, f); !others.empty()) {
    return Refusal(kernel_, f,
                   absl::StrCat(opcode, " is sent by others too: ",
                                absl::StrJoin(others, ", ")));
  }
  return absl::StrCat(
      start, " | sent no more, by ", absl::StrJoin(*sets, " or "), then,
      " | later ", later.Text(errors_),
      setters.empty()
          ? ""
          : absl::StrCat(" | set by=", absl::StrJoin(setters, ",")));
}

std::string EnosysTable::RowOfField(const FuseFunction &f,
                                    const BinaryOperator &asks) const {
  const clang::ASTContext &context = f.decl->getASTContext();
  std::string asked = WrittenAs(asks, context);
  if (!IsWritten(NameOfLvalue(asks.getLHS()->IgnoreParenImpCasts()))) {
    return Refusal(
        kernel_, f,
        absl::StrCat("no request has the answer that it asks: ", asked));
  }
  AllPaths all(program_, errors_);
  const Paths &paths = all.Of(f);
  Names stores;
  Names also;
  Names lookers;
  for (const Stmt *s : ThenOf(f, asks)) {
    const BinaryOperator *store = AssignmentOf(s);
    if (store == nullptr) {
      continue;
    }
    stores.insert(WrittenAs(*store, context));
    if (std::string name = NameStoredIn(s); IsOfConnection(name)) {
      lookers.merge(LookersAt(program_, name));
    }
    for (const Expr *each : paths.Deciding(s)) {
      if (each != &asks) {
        also.insert(WrittenAs(*each, context));
      }
    }
  }
  return stores.empty()
             ? Refusal(kernel_, f,
                       absl::StrCat("nothing is stored after ", asked))
             : absl::StrCat(kernel_, " enosys ", f.where, " | ", asked,
                            " | after asking ", absl::StrJoin(also, ", "),
                            " | then ", absl::StrJoin(stores, ", "),
                            lookers.empty()
                                ? ""
                                : absl::StrCat(" | asked by=",
                                               absl::StrJoin(lookers, ",")));
}

std::string EnosysTable::ChangesAfter(const FuseFunction &f,
                                      const BinaryOperator &asks) const {
  for (const Stmt *at : ThenOf(f, asks)) {
    const FuseFunction *callee = program_.Ours(CalleeOf(at));
    std::vector<const FuseFunction *> work = {callee};
    absl::flat_hash_set<const FuseFunction *> seen = {nullptr};
    while (!work.empty()) {
      const FuseFunction *one = work.back();
      work.pop_back();
      if (!seen.insert(one).second || IsAsker(*one)) {
        continue;
      }
      for (const Stmt *s : one->stmts) {
        if (std::string name = NameStoredIn(s); IsOfConnection(name)) {
          return absl::StrCat(NameOf(callee->decl),
                              ", which it calls then, changes `", name, "`");
        }
        work.push_back(program_.Ours(CalleeOf(s)));
      }
    }
  }
  return "";
}

std::vector<std::string> EnosysTable::RowsOf(
    const FuseFunction &f, std::span<const BinaryOperator *const> all,
    Names &opcodes) const {
  for (const BinaryOperator *asks : all) {
    if (std::string what = ChangesAfter(f, *asks); !what.empty()) {
      return {Refusal(kernel_, f, what)};
    }
  }
  EnosysRunner runner(known_, fields_,
                      -EnosysIn(all.front(), f.decl->getASTContext(), errors_));
  runner.Follow(f);
  if (!runner.why().empty()) {
    return {Refusal(kernel_, f, runner.why())};
  }
  std::vector<std::string> rows;
  Names asked;
  for (const BinaryOperator *asks : all) {
    auto of = runner.asked().find(asks);
    if (of == runner.asked().end()) {
      rows.push_back(RowOfField(f, *asks));
      continue;
    }
    asked.insert(of->second.begin(), of->second.end());
  }
  for (const std::string &opcode : asked) {
    rows.push_back(Row(f, runner, opcode));
    Names of = opcode == kUnknown ? askers_.For(f.where) : Names{opcode};
    opcodes.merge(of);
  }
  return rows;
}

std::vector<std::string> EnosysTable::Rows() const {
  std::vector<std::string> rows;
  Names asked;
  for (const auto &f : program_.functions()) {
    std::vector<const BinaryOperator *> asks = AsksOf(*f, errors_);
    if (StrayEnosys(*f, asks) != nullptr) {
      rows.push_back(Refusal(kernel_, *f, "it names ENOSYS in another way"));
    } else if (!asks.empty()) {
      std::vector<std::string> more = RowsOf(*f, asks, asked);
      rows.insert(rows.end(), more.begin(), more.end());
    }
  }
  Names others;
  for (const Opcode &one : opcodes_) {
    if (!asked.contains(one.name) &&
        absl::c_any_of(requests_, [&](std::string_view row) {
          return !AskerIn(row, one.name).empty();
        })) {
      others.insert(one.name);
    }
  }
  if (!others.empty()) {
    rows.push_back(absl::StrCat(kernel_, " enosys asked by nobody | ",
                                absl::StrJoin(others, ","), " | sent again"));
  }
  return rows;
}

}  // namespace

std::vector<std::string> EnosysRows(std::string_view kernel,
                                    std::span<clang::ASTContext *const> units,
                                    std::string_view root,
                                    std::span<const std::string> requests,
                                    std::span<const Opcode> opcodes) {
  FuseProgram program(units, root);
  ErrorNames errors(units);
  std::vector<std::string> rows =
      EnosysTable(kernel, program, requests, opcodes, errors).Rows();
  absl::c_sort(rows);
  return rows;
}

}  // namespace dcfs

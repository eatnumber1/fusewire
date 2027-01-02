// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/init_flags.h"

#include <array>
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
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/bit_ops.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_runner.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/reply_runner.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/MathExtras.h"

// What is taken for granted of the kernel:
// - while it takes the answer, or makes the request, nobody else stores in what
//   it looks at, and there is one of each struct: one connection, one mount;
// - a function outside fs/fuse stores in no field that is asked for here, and
//   gives the same each time that it is given the same.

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

// As in references.h: one that no kernel comes near.
constexpr int kMaxSteps = 1'000'000;

// The flags of a FUSE_INIT are in two words of 32 bits (uapi/linux/fuse.h).
constexpr int kWordBits = 32;
// The 32 bits of the first (uapi/linux/fuse.h).
constexpr uint64_t kLowWord = 0xffffffff;
constexpr std::string_view kOffered = "fuse_init_in.flags";
constexpr std::string_view kOffered2 = "fuse_init_in.flags2";
// What the kernel sets when it has no use for the answer, and the connection
// none for anything.
constexpr std::string_view kRefused = "fuse_conn.conn_error";
constexpr std::string_view kAnswered = "fuse_init_out.flags";
constexpr std::string_view kAnswered2 = "fuse_init_out.flags2";

// ---- What a path did (PathState::copied) ----

// What a field has that it stored in: `=FIELD=TEXT`.
constexpr std::string_view kHas = "=";
constexpr std::string_view kUnknown = "?";
// What it learned: one of these, and of what.
constexpr char kTrue = '1';
constexpr char kFalse = '0';

bool IsLearned(std::string_view one) {
  return one.front() == kTrue || one.front() == kFalse;
}

std::string Opposite(std::string one) {
  one.front() = one.front() == kTrue ? kFalse : kTrue;
  return one;
}

// What the path `log` stored in `name` last; empty for nothing.
std::string StoredBy(const PathLog &log, std::string_view name) {
  std::string has = absl::StrCat(kHas, name, kHas);
  auto it = absl::c_find_if(
      log, [&](std::string_view one) { return absl::StartsWith(one, has); });
  return it == log.end() ? "" : it->substr(has.size());
}

// ---- What decides what a field has ----

bool IsVariable(const Expr *absl_nonnull lvalue) {
  return NamedVariable(lvalue) != nullptr;
}

// What `pointer` starts as the address of, where that is all it ever has; null
// for none.
const Expr *absl_nullable OnlyAddress(
    const clang::VarDecl *absl_nullable pointer) {
  const auto *f =
      pointer == nullptr
          ? nullptr
          : llvm::dyn_cast<clang::FunctionDecl>(pointer->getDeclContext());
  if (f == nullptr || !pointer->isLocalVarDecl() || !pointer->hasInit()) {
    return nullptr;
  }
  Statements all;
  all.TraverseStmt(f->getBody());
  bool changes = absl::c_any_of(all.all, [&](const Stmt *absl_nonnull s) {
    const BinaryOperator *assign = AssignmentOf(s);
    const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s);
    bool by = unary != nullptr && (unary->isIncrementDecrementOp() ||
                                   unary->getOpcode() == clang::UO_AddrOf);
    return (assign != nullptr && NamedVariable(assign->getLHS()) == pointer) ||
           (by && NamedVariable(unary->getSubExpr()) == pointer);
  });
  return changes ? nullptr
                 : AddressedBy(pointer->getInit()->IgnoreParenCasts());
}

// What `lvalue` is, where it is written as `*(volatile int *)&x`, or as `*p`
// where `p` is `&x`, as the smp_store_release of an architecture does: `x`.
const Expr *absl_nonnull Bare(const Expr *absl_nonnull lvalue) {
  const Expr *bare = lvalue->IgnoreParens();
  for (;;) {
    const auto *through = llvm::dyn_cast<clang::UnaryOperator>(bare);
    if (through == nullptr || through->getOpcode() != clang::UO_Deref) {
      return bare;
    }
    const Expr *pointer = through->getSubExpr()->IgnoreParenCasts();
    const Expr *to = AddressedBy(pointer);
    if (to == nullptr) {
      to = OnlyAddress(NamedVariable(pointer));
    }
    if (to == nullptr) {
      return bare;
    }
    bare = to->IgnoreParens();
  }
}

// What `s` itself stores in.
std::vector<const Expr *> StoredIn(const Stmt *absl_nonnull s) {
  if (const BinaryOperator *assign = AssignmentOf(s)) {
    return {Bare(assign->getLHS())};
  }
  std::vector<const Expr *> in;
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s);
  if (unary != nullptr && unary->isIncrementDecrementOp()) {
    in.push_back(Bare(unary->getSubExpr()));
  } else if (const auto *assembly = llvm::dyn_cast<clang::GCCAsmStmt>(s)) {
    absl::c_transform(assembly->outputs(), std::back_inserter(in), Bare);
  }
  return in;
}

// Of a function and those that it calls, all that may change what some fields
// have at its end. What is left out changes no more than how many paths there
// are to run: where it was wrongly, paths differ and nothing says why, which
// is refused.
class Slice {
 public:
  Slice(const FuseProgram &program, AllPaths &paths, const FuseFunction &root,
        Names fields)
      : program_(program), paths_(paths), names_(std::move(fields)) {
    for (const FuseFunction *f : program.LedToBy(root)) {
      reached_.push_back(f);
    }
    size_t before = 0;
    do {
      before = Size();
      for (const FuseFunction *f : reached_) {
        for (const Stmt *s : f->stmts) {
          Look(*f, s);
        }
      }
    } while (Size() != before);
  }

  bool Has(const Stmt *absl_nonnull s) const { return parts_.contains(s); }
  bool HasField(std::string_view name) const { return names_.contains(name); }
  bool HasVariable(const clang::VarDecl *absl_nullable var) const {
    return variables_.contains(var);
  }
  // Whether it matters what `f` does, or returns to `call`.
  bool Follows(const FuseFunction &f, const CallExpr *absl_nonnull call) const {
    return does_.contains(&f) || Has(call);
  }

  // Whether what `lvalue` is matters. What is only at an address may be any
  // field whose address is taken; at that of a parameter, one it is given.
  bool Matters(const Expr *absl_nonnull lvalue) const {
    if (const clang::VarDecl *var = NamedVariable(lvalue)) {
      return variables_.contains(var);
    }
    if (lvalue->getType()->isRecordType()) {
      return HasOneOf(*RecordOf(lvalue->getType()));
    }
    if (const clang::MemberExpr *member = MemberOf(lvalue)) {
      return names_.contains(NameOfField(FieldOf(member))) ||
             SharesUnion(*member);
    }
    const auto *at = llvm::dyn_cast<clang::UnaryOperator>(lvalue);
    const auto *parameter =
        at == nullptr || at->getOpcode() != clang::UO_Deref
            ? nullptr
            : llvm::dyn_cast_or_null<clang::ParmVarDecl>(
                  NamedVariable(at->getSubExpr()->IgnoreParenImpCasts()));
    return parameter == nullptr ? addressed_ : given_.contains(parameter);
  }

  // Whether what is stored in `member` is also in a field that matters: both
  // are in one union.
  bool SharesUnion(const clang::MemberExpr &member) const {
    for (const clang::MemberExpr *at = &member; at != nullptr;
         at = at->isArrow() ? nullptr : MemberOf(at->getBase())) {
      const clang::RecordDecl *of = FieldOf(at)->getParent();
      if (of->isUnion() && HasOneOf(*of)) {
        return true;
      }
    }
    return false;
  }

 private:
  // Whether a field that matters is in a `record`, or in a struct in it.
  bool HasOneOf(const clang::RecordDecl &record) const {
    std::vector<const clang::RecordDecl *> work = {&record};
    while (!work.empty()) {
      const clang::RecordDecl *one = work.back()->getDefinition();
      work.pop_back();
      for (const clang::FieldDecl *field : one->fields()) {
        if (names_.contains(NameOfField(field))) {
          return true;
        }
        clang::QualType type(field->getType()->getBaseElementTypeUnsafe(), 0);
        if (type->isRecordType()) {
          work.push_back(RecordOf(type));
        }
      }
    }
    return false;
  }
  size_t Size() const {
    return parts_.size() + names_.size() + variables_.size() + does_.size() +
           returns_.size() + given_.size() + (addressed_ ? 1 : 0);
  }

  // What a variable starts with, `init`, matters: of a struct, the fields that
  // do.
  void WantStart(const Expr *absl_nullable init) {
    const auto *list = llvm::dyn_cast_or_null<clang::InitListExpr>(init);
    if (list == nullptr || !list->getType()->isStructureType()) {
      Want(init);
      return;
    }
    unsigned index = 0;
    for (const clang::FieldDecl *field :
         list->getType()->getAsRecordDecl()->getDefinition()->fields()) {
      if (!field->isUnnamedBitField()) {
        const Expr *one = list->getInit(index++);
        if (names_.contains(NameOfField(field))) {
          Want(one);
        }
      }
    }
  }

  // What `e` comes to matters.
  void Want(const Stmt *absl_nullable e) {
    if (e == nullptr || parts_.contains(e)) {
      return;
    }
    Statements all;
    all.TraverseStmt(e);
    for (const Stmt *s : all.all) {
      parts_.insert(s);
      const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
      if (member != nullptr && !member->getType()->isRecordType()) {
        names_.insert(NameOfField(FieldOf(member)));
      } else if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s)) {
        variables_.insert(llvm::dyn_cast<clang::VarDecl>(ref->getDecl()));
      } else if (const FuseFunction *f = program_.Ours(CalleeOf(s))) {
        returns_.insert(f);
      }
    }
  }

  // Whether `s`, of `f`, is run matters.
  void WantRun(const FuseFunction &f, const Stmt *absl_nonnull s) {
    for (const Expr *condition : paths_.Of(f).DecidingAll(s)) {
      Want(condition);
    }
  }

  // Notes the parameters that `call`, of `callee`, gives what a field has the
  // address of.
  void Give(const CallExpr &call, const FuseFunction &callee) {
    for (unsigned i = 0; i < callee.decl->getNumParams(); ++i) {
      const Expr *to = AddressedBy(call.getArg(i)->IgnoreParenCasts());
      const clang::ParmVarDecl *parameter = callee.decl->getParamDecl(i);
      // An address that it was given itself.
      const auto *from = llvm::dyn_cast_or_null<clang::ParmVarDecl>(
          NamedVariable(call.getArg(i)->IgnoreParenImpCasts()));
      if ((to != nullptr && names_.contains(NameOfLvalue(to))) ||
          given_.contains(from)) {
        given_.insert(parameter);
      }
    }
  }

  void Look(const FuseFunction &f, const Stmt *absl_nonnull s) {
    LookAtStore(f, s);
    if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s)) {
      LookAtStarts(*declared);
    }
    if (const auto *returned = llvm::dyn_cast<clang::ReturnStmt>(s);
        returned != nullptr && returns_.contains(&f)) {
      Want(returned->getRetValue());
      WantRun(f, s);
    }
    if (const FuseFunction *callee = program_.Ours(CalleeOf(s))) {
      LookAtCall(f, *llvm::cast<CallExpr>(s), *callee);
    }
  }

  void LookAtStore(const FuseFunction &f, const Stmt *absl_nonnull s) {
    if (const auto *e = llvm::dyn_cast<Expr>(s)) {
      const Expr *to = AddressedBy(e);
      addressed_ =
          addressed_ || (to != nullptr && names_.contains(NameOfLvalue(to)));
    }
    if (absl::c_any_of(StoredIn(s), [&](const Expr *absl_nonnull lvalue) {
          return Matters(lvalue);
        })) {
      Want(s);
      WantRun(f, s);
      does_.insert(&f);
    }
  }

  void LookAtStarts(const clang::DeclStmt &declared) {
    for (const clang::Decl *d : declared.decls()) {
      const auto *var = llvm::dyn_cast<clang::VarDecl>(d);
      if (var != nullptr && variables_.contains(var)) {
        WantStart(var->getInit());
      }
    }
  }

  void LookAtCall(const FuseFunction &f, const CallExpr &call,
                  const FuseFunction &callee) {
    Give(call, callee);
    if (does_.contains(&callee)) {
      WantRun(f, &call);
      does_.insert(&f);
    } else if (!Has(&call)) {
      return;
    }
    for (unsigned i = 0; i < callee.decl->getNumParams(); ++i) {
      if (variables_.contains(callee.decl->getParamDecl(i))) {
        Want(call.getArg(i));
      }
    }
  }

  const FuseProgram &program_;
  AllPaths &paths_;
  std::vector<const FuseFunction *> reached_;
  absl::flat_hash_set<const Stmt *> parts_;
  Names names_;
  absl::flat_hash_set<const clang::VarDecl *> variables_;
  // The functions that store what matters, or call one that does; and those
  // that return it.
  absl::flat_hash_set<const FuseFunction *> does_;
  absl::flat_hash_set<const FuseFunction *> returns_;
  // The parameters that have the address of a field.
  absl::flat_hash_set<const clang::ParmVarDecl *> given_;
  bool addressed_ = false;  // whether any has that of one
};

// ---- The paths ----

// `text` as a part of something longer.
std::string Part(std::string_view text) {
  return absl::StrContains(text, ' ') ? absl::StrCat("(", text, ")")
                                      : std::string(text);
}

// How `v` is written; empty for what is not known.
std::string TextOf(const State &s, const Val &v) {
  if (v.kind == Kind::kInt) {
    return absl::StrCat(v.n);
  }
  if (v.kind == Kind::kStatic) {
    return v.n == 0 ? absl::StrCat("&", v.decl->getName().str()) : "";
  }
  std::string_view said = SaidOf(s, v);
  if (said.empty()) {
    return "";
  }
  if (v.kind == Kind::kTruth) {
    return v.n != 0 ? "" : absl::StrCat(v.negated ? "!" : "!!", Part(said));
  }
  return v.n == 0 ? std::string(said) : absl::StrCat(said, " + ", v.n);
}

class InitRunner : public PathRunner {
 public:
  explicit InitRunner(const Slice &slice, const FuseProgram &program)
      : PathRunner(kMaxSteps, /*counts=*/true),
        slice_(slice),
        program_(program) {}

  // Each path's log.
  void Follow(const FuseFunction &f) {
    State s;
    std::vector<Val> arguments;
    for (const clang::ParmVarDecl *parameter : f.decl->parameters()) {
      arguments.push_back(Known(s, parameter->getName().str()));
    }
    for (Outcome &end : Run(f.decl, arguments, std::move(s))) {
      logs_.insert(LogOf(end.state));
    }
  }

  const std::string &why() const { return why_; }
  const absl::btree_set<PathLog> &logs() const { return logs_; }

 protected:
  void Refuse(std::string_view why) override {
    if (why_.empty()) {
      why_ = running_.empty()
                 ? std::string(why)
                 : absl::StrCat(NameOf(running_.back()), ": ", why);
    }
  }
  bool Refused() const override { return !why_.empty(); }
  std::string WhereOf(
      const clang::FunctionDecl *absl_nonnull f) const override {
    return std::string(NameOf(f));
  }
  Val Load(State &s, const Val &address,
           const Expr *absl_nonnull lvalue) override;
  void Store(State &s, const Val &address, Val v,
             const Expr *absl_nonnull lvalue) override;
  Outcomes Call(State s, const CallExpr *absl_nonnull e) override;
  void Assembly(State &s, const std::vector<Val> &given) override {
    Give(s, given);
  }
  void AssemblyOf(State &s, const clang::AsmStmt &assembly,
                  const std::vector<Val> &given) override;
  void Cleanup(State & /*s*/, const clang::VarDecl & /*var*/) override {}
  Val Computed(State &s, const BinaryOperator *absl_nonnull e, const Val &v,
               const Val &left, const Val &right) override;
  Val Changed(State &s, const BinaryOperator *absl_nonnull e, const Val &v,
              const Val &left, const Val &right) override {
    return Computed(s, e, v, left, right);
  }
  Val Narrowed(State &s, const Val &v, const Expr & /*from*/) override {
    std::string text = TextOf(s, v);
    return text.empty() ? Val{} : Known(s, absl::StrCat("narrow ", Part(text)));
  }
  void Learned(State &s, const Val &v, bool nonzero) override {
    std::string_view said = SaidOf(s, v);
    if (!said.empty() && v.n == 0) {
      Note(s, absl::StrCat(
                  std::string(1, nonzero != v.negated ? kTrue : kFalse), said));
    }
  }

 private:
  // What `text` says, as a path has learned it.
  static Val Known(State &s, std::string text) {
    PathLog log = LogOf(s);
    if (log.contains(absl::StrCat(std::string(1, kFalse), text))) {
      return Val::Int(0);
    }
    bool is = log.contains(absl::StrCat(std::string(1, kTrue), text));
    return s.New({.nonzero = is, .field = std::move(text)});
  }
  // What memory of this path's own is, nobody knows once `given` went out.
  static void Give(State &s, const std::vector<Val> &given) {
    for (int base : s.Give(given)) {
      s.Lose(base);
    }
  }
  // What `e`, a call of `name`, returns of `given`.
  Val Made(State &s, std::string_view name, const std::vector<Val> &given,
           const CallExpr *absl_nonnull e) const {
    std::vector<std::string> texts;
    texts.reserve(given.size());
    for (size_t i = 0; i < given.size(); ++i) {
      texts.push_back(
          Written(s, given[i], e->getArg(static_cast<unsigned>(i))));
    }
    if (!absl::c_linear_search(texts, "")) {
      return Known(s, absl::StrCat(name, "(", absl::StrJoin(texts, ", "), ")"));
    }
    // Memory that it is given, or not.
    return e->getType()->isPointerType() ? Known(s, SourceText(*e, Context()))
                                         : Val{};
  }
  // The name of `lvalue`, at `address`; empty for none.
  static std::string NameAt(const Val &address,
                            const Expr *absl_nonnull lvalue) {
    std::string name = NameOfLvalue(Bare(lvalue));
    return name.empty() && address.kind == Kind::kStatic && address.n == 0
               ? address.decl->getName().str()
               : name;
  }
  // How `e`, which has `v`, is written: a constant by its name.
  std::string Written(const State &s, const Val &v,
                      const Expr *absl_nonnull e) const {
    return ConstantOf(e->IgnoreParenImpCasts(), Context()).has_value()
               ? ConstantAs(*e->IgnoreParenImpCasts(), Context())
               : TextOf(s, v);
  }
  // What this path has stored in `name`; nothing for one that it has not.
  static std::optional<Val> StoredIn(State &s, std::string_view name);
  // Stores `v`, at `address`, which is the path's own.
  void StoreOwn(State &s, const Val &address, const Val &v,
                const Expr *absl_nonnull lvalue);
  static bool IsLocal(const State &s, const Val &address) {
    return address.base >= 0 && s.IsLocal(address.base);
  }

  const Slice &slice_;
  const FuseProgram &program_;
  std::string why_;
  absl::btree_set<PathLog> logs_;
};

Val InitRunner::Load(State &s, const Val &address,
                     const Expr *absl_nonnull lvalue) {
  if (IsLocal(s, address)) {
    // What it has now was not followed (StoreOwn).
    if (IsVariable(lvalue) && !slice_.HasVariable(NamedVariable(lvalue))) {
      return s.New();
    }
    Val v = address.kind == Kind::kPointer
                ? s.Held({address.base, address.n}, WidthOf(lvalue, Context()))
                      .value_or(Val{})
                : Val{};
    return v.kind == Kind::kAny ||
                   (!slice_.Has(lvalue) && !SaidOf(s, v).empty())
               ? s.New()
               : v;
  }
  std::string name = NameAt(address, lvalue);
  if (!slice_.Has(lvalue) || name.empty()) {
    return s.New();
  }
  std::optional<Val> stored = StoredIn(s, name);
  return stored.has_value() ? *stored : Known(s, std::move(name));
}

std::optional<Val> InitRunner::StoredIn(State &s, std::string_view name) {
  std::string text = StoredBy(LogOf(s), name);
  if (text.empty()) {
    return std::nullopt;
  }
  if (int64_t n = 0; absl::SimpleAtoi(text, &n)) {
    return Val::Int(n);
  }
  return text == kUnknown ? s.New() : Known(s, std::move(text));
}

void InitRunner::StoreOwn(State &s, const Val &address, const Val &v,
                          const Expr *absl_nonnull lvalue) {
  if (IsVariable(lvalue) && !slice_.HasVariable(NamedVariable(lvalue))) {
    return;
  }
  if (address.kind != Kind::kPointer) {
    s.Lose(address.base);
    return;
  }
  s.Put({address.base, address.n}, WidthOf(lvalue, Context()),
        v.kind == Kind::kAny ? s.New() : v);
}

void InitRunner::Store(State &s, const Val &address, Val v,
                       const Expr *absl_nonnull lvalue) {
  if (IsLocal(s, address)) {
    StoreOwn(s, address, v, lvalue);
    return;
  }
  if (lvalue->getType()->isRecordType()) {
    if (slice_.Matters(lvalue)) {
      Refuse(absl::StrCat("it stores a whole struct: ",
                          SourceText(*lvalue, Context())));
    }
    return;
  }
  std::string name = NameAt(address, lvalue);
  if (name.empty()) {
    Refuse(absl::StrCat("it stores where is not known: ",
                        SourceText(*lvalue, Context())));
    return;
  }
  if (address.kind == Kind::kStatic) {
    Refuse(absl::StrCat("it changes `", name, "`, which it asks too"));
    return;
  }
  if (!slice_.HasField(name)) {
    return;
  }
  if (slice_.SharesUnion(*MemberOf(Bare(lvalue)))) {
    Refuse(absl::StrCat("it stores in a union: ", name));
    return;
  }
  std::string text = TextOf(s, v);
  PathLog log = LogOf(s);
  std::string has = absl::StrCat(kHas, name, kHas);
  absl::erase_if(
      log, [&](std::string_view one) { return absl::StartsWith(one, has); });
  log.insert(absl::StrCat(has, text.empty() ? kUnknown : text));
  SetLog(s, log);
}

void InitRunner::AssemblyOf(State &s, const clang::AsmStmt &assembly,
                            const std::vector<Val> &given) {
  Assembly(s, given);
  if (!slice_.Has(&assembly)) {
    return;
  }
  // smp_store_release(p, v) stores v at p, whatever the instruction is
  // (Documentation/memory-barriers.txt). What others store is not known.
  bool release = MacroAround(assembly, Context()) == "smp_store_release" &&
                 assembly.getNumOutputs() == 1 && assembly.getNumInputs() == 1;
  const auto &gcc = llvm::cast<clang::GCCAsmStmt>(assembly);
  size_t i = 0;
  for (const Expr *output : gcc.outputs()) {
    Store(s, given.at(i++), release ? given.back() : Val{}, Bare(output));
  }
}

InitRunner::Outcomes InitRunner::Call(State s, const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const clang::FunctionDecl *callee = e->getDirectCallee();
  const FuseFunction *ours = program_.Ours(callee);
  if (ours != nullptr && slice_.Follows(*ours, e)) {
    return Run(ours->decl, given, std::move(s));
  }
  Val returned;
  if (callee != nullptr && NameOf(callee) == "__builtin_constant_p") {
    // The compiler's to say, and the same is done either way.
  } else if (callee != nullptr && NameOf(callee) == "__builtin_expect") {
    returned = given.front();
  } else if (callee != nullptr && ours == nullptr && slice_.Has(e)) {
    returned = Made(s, NameOf(callee), given, e);
  }
  for (const Expr *one : e->arguments()) {
    const Expr *to = AddressedBy(one->IgnoreParenCasts());
    std::string name = to == nullptr ? "" : NameOfLvalue(Bare(to));
    if (ours == nullptr && slice_.HasField(name) &&
        !one->getType()->getPointeeType().isConstQualified()) {
      Refuse(absl::StrCat("it gives `", name, "` to ",
                          SourceText(*e->getCallee(), Context())));
    }
  }
  Give(s, given);
  if (returned.kind == Kind::kAny) {
    returned = s.New();
  }
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

// What the bits of `right` in the flags of the answer are, where `left` is
// that.
std::optional<std::string> FlagsIn(std::string_view left, int64_t right,
                                   std::string_view written) {
  bool low = left == kAnswered;
  bool both = left == absl::StrCat(kAnswered, " | (", kAnswered2, " << ",
                                   kWordBits, ")");
  if (!low && !both) {
    return std::nullopt;
  }
  return low && (static_cast<uint64_t>(right) & kLowWord) == 0
             ? ""
             : std::string(written);
}

Val InitRunner::Computed(State &s, const BinaryOperator *absl_nonnull e,
                         const Val &v, const Val &left, const Val &right) {
  if (v.kind != Kind::kAny || !slice_.Has(e)) {
    return v;
  }
  clang::BinaryOperatorKind op =
      e->isCompoundAssignmentOp()
          ? BinaryOperator::getOpForCompoundAssignment(e->getOpcode())
          : e->getOpcode();
  if (left.kind == Kind::kInt && right.kind == Kind::kInt &&
      op == clang::BO_Shr) {
    return Val::Int(static_cast<int64_t>(static_cast<uint64_t>(left.n) >>
                                         static_cast<uint64_t>(right.n)));
  }
  std::string from = Written(s, left, e->getLHS());
  std::string by = Written(s, right, e->getRHS());
  if (from.empty() || by.empty()) {
    return v;
  }
  if (op == clang::BO_And && right.kind == Kind::kInt) {
    if (std::optional<std::string> flags = FlagsIn(from, right.n, by)) {
      return flags->empty() ? Val::Int(0) : Known(s, *std::move(flags));
    }
  }
  return Known(
      s, absl::StrCat(Part(from), " ", BinaryOperator::getOpcodeStr(op).str(),
                      " ", Part(by)));
}

// ---- What the paths say ----

// When the paths `so` are taken and not `others`: any of these, each a number
// of things that a path learned. Nothing where paths differ, and no path
// learned why.
std::optional<absl::btree_set<PathLog>> When(
    const std::vector<PathLog> &so, const std::vector<PathLog> &others) {
  auto excludes = [&](const PathLog &all) {
    return absl::c_all_of(others, [&](const PathLog &other) {
      return absl::c_any_of(all, [&](const std::string &one) {
        return other.contains(Opposite(one));
      });
    });
  };
  absl::btree_set<PathLog> when;
  for (const PathLog &log : so) {
    PathLog least;
    absl::c_copy_if(log, std::inserter(least, least.end()), IsLearned);
    if (!excludes(least)) {
      return std::nullopt;
    }
    for (const std::string &one : PathLog(least)) {
      least.erase(one);
      if (!excludes(least)) {
        least.insert(one);
      }
    }
    when.insert(std::move(least));
  }
  // One that the others say already.
  for (const PathLog &one : absl::btree_set<PathLog>(when)) {
    when.erase(one);
    bool all = absl::c_all_of(so, [&](const PathLog &log) {
      return absl::c_any_of(when, [&](const PathLog &each) {
        return absl::c_includes(log, each);
      });
    });
    if (!all) {
      when.insert(one);
    }
  }
  return when;
}

// `text`, or that it is not so.
std::string TextOf(std::string_view text, bool is) {
  constexpr std::array<std::pair<std::string_view, std::string_view>, 6> kNot =
      {{{" == ", " != "},
        {" != ", " == "},
        {" < ", " >= "},
        {" >= ", " < "},
        {" > ", " <= "},
        {" <= ", " > "}}};
  if (is) {
    return absl::StrContains(text, " | ") ? Part(text) : std::string(text);
  }
  int depth = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    depth += text[i] == '(' ? 1 : 0;
    depth -= text[i] == ')' ? 1 : 0;
    for (const auto &[one, other] : kNot) {
      if (depth == 0 && absl::StartsWith(text.substr(i), one)) {
        return absl::StrCat(text.substr(0, i), other,
                            text.substr(i + one.size()));
      }
    }
  }
  return absl::StrCat("!", Part(text));
}

std::string TextOf(const absl::btree_set<PathLog> &when) {
  std::vector<std::string> any;
  for (const PathLog &all : when) {
    any.push_back(absl::StrJoin(
        all, " && ", [](std::string *absl_nonnull out, std::string_view one) {
          absl::StrAppend(out, TextOf(one.substr(1), one.front() == kTrue));
        }));
  }
  if (any.size() == 1) {
    return any.front().empty() ? "always" : absl::StrCat("if ", any.front());
  }
  return absl::StrCat(
      "if ",
      absl::StrJoin(any, " || ",
                    [](std::string *absl_nonnull out, std::string_view one) {
                      absl::StrAppend(out, "(", one, ")");
                    }));
}

// ---- The rows ----

// Whether what a store in `name` changes may matter to who answers: not a
// field of a work that the kernel gives itself to do later.
bool IsKept(std::string_view name) {
  return !name.empty() && !absl::StartsWith(name, "work_struct.");
}

class InitTable {
 public:
  InitTable(std::string_view kernel, const FuseProgram &program,
            const ErrorNames &errors)
      : kernel_(kernel), program_(program), paths_(program, errors) {}

  std::vector<std::string> Rows() {
    for (const auto &f : program_.functions()) {
      if (HasStoreOf(*f, kOffered)) {
        AddOffered(*f);
      }
    }
    for (const auto &f : program_.functions()) {
      if (Looks(*f, kAnswered)) {
        AddTaken(*f);
      }
    }
    return std::move(rows_);
  }

 private:
  static bool Looks(const FuseFunction &f, std::string_view name) {
    return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
      const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
      return member != nullptr && NameOfField(FieldOf(member)) == name;
    });
  }
  void Add(std::string_view what, const FuseFunction &f, std::string_view row) {
    rows_.push_back(
        absl::StrCat(kernel_, " init ", what, " ", f.where, " | ", row));
  }
  void Refuse(const FuseFunction &f, std::string_view of,
              std::string_view why) {
    rows_.push_back(absl::StrCat(kernel_, " ", f.where,
                                 " not derived: FUSE_INIT: ", of, ": ", why));
  }
  // The value and name of each flag that `f` names.
  static absl::btree_set<std::pair<int64_t, std::string>> FlagsOf(
      const FuseFunction &f);
  // The logs of the paths of `f` with what may change `fields`; none, and a row
  // that says why, where it was refused.
  std::vector<PathLog> LogsOf(const FuseFunction &f, const Names &fields);
  void AddOffered(const FuseFunction &f);
  void AddTaken(const FuseFunction &f);
  void AddField(const FuseFunction &f, const std::string &name);
  void RefuseOtherLooks(const FuseFunction &f, const Names &ignored);

  std::string kernel_;
  const FuseProgram &program_;
  AllPaths paths_;
  std::vector<std::string> rows_;
  Names offered_;
};

absl::btree_set<std::pair<int64_t, std::string>> InitTable::FlagsOf(
    const FuseFunction &f) {
  absl::btree_set<std::pair<int64_t, std::string>> flags;
  const clang::ASTContext &context = f.decl->getASTContext();
  for (const Stmt *s : f.stmts) {
    const auto *e = llvm::dyn_cast<BinaryOperator>(s);
    if (e == nullptr || (!e->isBitwiseOp() && !e->isCompoundAssignmentOp())) {
      continue;
    }
    for (const Expr *side : {e->getLHS(), e->getRHS()}) {
      const Expr *flag = side->IgnoreParenImpCasts();
      std::optional<int64_t> n = ConstantOf(flag, context);
      if (n.has_value() && llvm::isPowerOf2_64(static_cast<uint64_t>(*n))) {
        flags.emplace(*n, ConstantAs(*flag, context));
      }
    }
  }
  absl::erase_if(flags, [](const auto &flag) {
    return !absl::StartsWith(flag.second, "FUSE_");
  });
  return flags;
}

std::vector<PathLog> InitTable::LogsOf(const FuseFunction &f,
                                       const Names &fields) {
  Slice slice(program_, paths_, f, fields);
  InitRunner runner(slice, program_);
  runner.Follow(f);
  if (!runner.why().empty()) {
    Refuse(f, absl::StrJoin(fields, ","), runner.why());
    return {};
  }
  return {runner.logs().begin(), runner.logs().end()};
}

// The flags that the path `log` offers, of both words; nothing where that is
// not known.
std::optional<uint64_t> OfferedBy(const PathLog &log) {
  std::array<int64_t, 2> words = {0, 0};
  std::string low = StoredBy(log, kOffered);
  std::string high = StoredBy(log, kOffered2);
  // A kernel has no second word that stores none.
  if (!absl::SimpleAtoi(low, words.data()) ||
      (!high.empty() && !absl::SimpleAtoi(high, &words.back()))) {
    return std::nullopt;
  }
  return (static_cast<uint64_t>(words.front()) & kLowWord) |
         (static_cast<uint64_t>(words.back()) << kWordBits);
}

void InitTable::AddOffered(const FuseFunction &f) {
  std::vector<PathLog> logs =
      LogsOf(f, {std::string(kOffered), std::string(kOffered2)});
  if (logs.empty()) {
    return;
  }
  std::vector<std::pair<uint64_t, PathLog>> paths;
  uint64_t nameless = 0;
  for (PathLog &log : logs) {
    std::optional<uint64_t> flags = OfferedBy(log);
    if (!flags.has_value()) {
      Refuse(f, kOffered, "it stores what is not known");
      return;
    }
    nameless |= *flags;
    paths.emplace_back(*flags, std::move(log));
  }
  for (const auto &[bit, name] : FlagsOf(f)) {
    nameless &= ~static_cast<uint64_t>(bit);
    std::vector<PathLog> with;
    std::vector<PathLog> without;
    for (const auto &[flags, log] : paths) {
      bool has = (flags & static_cast<uint64_t>(bit)) != 0;
      (has ? with : without).push_back(log);
    }
    if (with.empty()) {
      continue;
    }
    offered_.insert(name);
    std::optional<absl::btree_set<PathLog>> when = When(with, without);
    if (!when.has_value()) {
      Refuse(f, name, "nothing says when it is offered");
      continue;
    }
    Add("offers", f, absl::StrCat(name, " | ", TextOf(*when)));
  }
  if (nameless != 0) {
    Refuse(f, kOffered, "it offers a flag that it gives no name of FUSE_");
  }
}

// The paths by what they store.
using ByValue = absl::btree_map<std::string, std::vector<PathLog>>;

std::vector<PathLog> OthersOf(const ByValue &paths, std::string_view value) {
  std::vector<PathLog> others;
  for (const auto &[other, logs] : paths) {
    if (other != value) {
      others.insert(others.end(), logs.begin(), logs.end());
    }
  }
  return others;
}

void InitTable::AddField(const FuseFunction &f, const std::string &name) {
  ByValue by_value;
  for (PathLog &log : LogsOf(f, {name, std::string(kRefused)})) {
    if (name == kRefused || StoredBy(log, kRefused) != "1") {
      std::string value = StoredBy(log, name);
      by_value[value == name ? "" : value].push_back(std::move(log));
    }
  }
  if (by_value.contains(kUnknown)) {
    Refuse(f, name, "it stores what is not known");
    return;
  }
  for (const auto &[value, so] : by_value) {
    if (value.empty()) {
      continue;
    }
    std::optional<absl::btree_set<PathLog>> when =
        When(so, OthersOf(by_value, value));
    if (!when.has_value()) {
      Refuse(f, name, "nothing says when it is stored in");
      return;
    }
    Add("sets", f, absl::StrCat(name, "=", value, " | ", TextOf(*when)));
  }
}

// Whether `s` is the store of an smp_store_release, which one architecture does
// by assembly and another by an assignment: what it stores is for others to see
// from then on, also where it is a pointer, as fuse_chan.ring.
bool IsRelease(const Stmt &s, const clang::ASTContext &context) {
  return MacroAround(s, context) == "smp_store_release";
}

// The fields that `f` stores in and the connection keeps.
Names FieldsOf(const FuseFunction &f) {
  Names fields;
  for (const Stmt *s : f.stmts) {
    const BinaryOperator *assign = AssignmentOf(s);
    for (const Expr *lvalue : StoredIn(s)) {
      std::string name = NameOfLvalue(lvalue);
      // The kernel's own objects are no matter of the answer.
      if (IsKept(name) &&
          (!lvalue->getType()->isPointerType() || assign == nullptr ||
           IsRelease(*s, f.decl->getASTContext()) ||
           AddressedBy(assign->getRHS()) != nullptr)) {
        fields.insert(std::move(name));
      }
    }
  }
  return fields;
}

// The flag of `flags` that `s` is; empty for none.
std::string FlagNamed(const Stmt *absl_nonnull s, const Names &flags,
                      const clang::ASTContext &context) {
  const auto *e = llvm::dyn_cast<Expr>(s);
  // The text of a static_assert has no type.
  std::optional<int64_t> n = e == nullptr || e->getType().isNull()
                                 ? std::nullopt
                                 : ConstantOf(e, context);
  if (!n.has_value() || !llvm::isPowerOf2_64(static_cast<uint64_t>(*n))) {
    return "";
  }
  std::string name = ConstantAs(*e, context);
  return flags.contains(name) ? name : "";
}

// The field of the connection that `s`, a call of a function of bitops.h,
// changes a bit of; empty for anything else.
std::string BitChangedBy(const Stmt *absl_nonnull s) {
  const clang::FunctionDecl *callee = CalleeOf(s);
  std::optional<BitOp> op =
      callee == nullptr ? std::nullopt : BitOpOf(NameOf(callee));
  const auto *call = llvm::dyn_cast<CallExpr>(s);
  if (!op.has_value() || !op->to.has_value()) {
    return "";
  }
  // The last says where.
  const Expr *in =
      AddressedBy(call->getArg(call->getNumArgs() - 1)->IgnoreParenCasts());
  std::string name = in == nullptr ? "" : NameOfLvalue(in);
  return IsKept(name) ? name : "";
}

// Refuses what `f`, which takes the answer or is called for that, does with a
// flag or a bit that no row has: a flag of `ignored` that it names, as where it
// gives it to a function that asks for it; and a bit that it changes by a
// function of bitops.h.
void InitTable::RefuseOtherLooks(const FuseFunction &f, const Names &ignored) {
  for (const Stmt *s : f.stmts) {
    if (std::string flag = FlagNamed(s, ignored, f.decl->getASTContext());
        !flag.empty()) {
      Refuse(f, flag, "it is named in no operation on bits");
    }
    if (std::string field = BitChangedBy(s); !field.empty()) {
      Refuse(f, field, "a bit of it is changed by a function of bitops.h");
    }
  }
}

void InitTable::AddTaken(const FuseFunction &f) {
  Names fields;
  Names ignored = offered_;
  for (const FuseFunction *each : program_.LedToBy(f)) {
    for (const auto &[bit, name] : FlagsOf(*each)) {
      ignored.erase(name);
    }
    fields.merge(FieldsOf(*each));
  }
  for (const FuseFunction *each : program_.LedToBy(f)) {
    RefuseOtherLooks(*each, ignored);
  }
  if (!ignored.empty()) {
    Add("ignores", f, absl::StrJoin(ignored, ","));
  }
  for (const std::string &name : fields) {
    AddField(f, name);
    Names lookers = LookersAt(program_, name);
    lookers.erase(f.where);
    if (!lookers.empty()) {
      rows_.push_back(absl::StrCat(kernel_, " init asked ", name,
                                   " | by=", absl::StrJoin(lookers, ",")));
    }
  }
}

}  // namespace

std::vector<std::string> InitRows(std::string_view kernel,
                                  std::span<clang::ASTContext *const> units,
                                  std::string_view root) {
  FuseProgram program(units, root);
  ErrorNames errors(units);
  std::vector<std::string> rows = InitTable(kernel, program, errors).Rows();
  absl::c_sort(rows);
  return rows;
}

}  // namespace dcfs

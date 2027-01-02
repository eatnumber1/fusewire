// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/opened_files.h"

#include <array>
#include <bit>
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
#include "absl/container/btree_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/ParentMap.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_runner.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::BinaryOperator;
using clang::CallExpr;
using clang::Expr;
using clang::FunctionDecl;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

// As in references.h: one that no kernel comes near.
constexpr int kMaxSteps = 100'000;
// fmode_t is an unsigned int (include/linux/types.h).
constexpr int64_t kModeBits = 32;
constexpr std::string_view kMode = "file.f_mode";

// What every file of fs/fuse that can be opened with O_DIRECT has, or it is
// refused (references.cc): its pages' operations, with a direct_IO.
constexpr auto kHas = std::to_array<std::string_view>(
    {"address_space.a_ops", "address_space_operations.direct_IO"});

constexpr std::string_view kRelease = "file_operations.release";

// What finish_open does it by.
constexpr auto kFollowed =
    std::to_array<std::string_view>({"do_dentry_open", "__BUG_ON"});

// The definition of `name` in `units`; null when there is none.
const FunctionDecl *absl_nullable DefinitionOf(
    std::string_view name, std::span<clang::ASTContext *const> units) {
  for (const clang::ASTContext *absl_nonnull unit : units) {
    for (const clang::Decl *absl_nonnull d :
         unit->getTranslationUnitDecl()->decls()) {
      const auto *f = llvm::dyn_cast<FunctionDecl>(d);
      if (f != nullptr && f->doesThisDeclarationHaveABody() &&
          NameOf(f) == name) {
        return f;
      }
    }
  }
  return nullptr;
}

// Whether `all`, the statements of a function, do no more with the f_mode of a
// file than load it and assign to it: nothing else is followed, as a pointer to
// it.
bool OnlyLoadsAndAssigns(std::span<const clang::Stmt *const> all) {
  int others = 0;
  for (const clang::Stmt *absl_nonnull s : all) {
    if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
        member != nullptr && NameOfLvalue(member) == kMode) {
      ++others;
    }
    const auto *load = llvm::dyn_cast<clang::ImplicitCastExpr>(s);
    const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
    const Expr *of = nullptr;
    if (load != nullptr && load->getCastKind() == clang::CK_LValueToRValue) {
      of = load->getSubExpr();
    } else if (assign != nullptr && assign->isAssignmentOp()) {
      of = assign->getLHS();
    }
    if (of != nullptr && NameOfLvalue(of) == kMode) {
      --others;
    }
  }
  return others == 0;
}

// Whether `in`, a part of a function whose parents are `parents`, leaves the
// release of a file where it is: only whether there is one is asked, and it is
// called. Who has it by another name may call it later.
bool LeavesRelease(const clang::Stmt *absl_nonnull in,
                   const clang::ParentMap &parents) {
  const auto *e = llvm::dyn_cast<Expr>(in);
  if (e != nullptr && e->isPRValue() && !llvm::isa<clang::InitListExpr>(e) &&
      IsRecord(e->getType(), "file_operations") &&
      !e->getType()->isPointerType()) {
    return false;  // all of them are copied
  }
  const auto *member = llvm::dyn_cast<clang::MemberExpr>(in);
  if (member == nullptr || NameOfLvalue(member) != kRelease) {
    return true;
  }
  const clang::Stmt *load = parents.getParentIgnoreParens(member);
  const clang::Stmt *use = parents.getParentIgnoreParens(load);
  const auto *call = llvm::dyn_cast_or_null<CallExpr>(use);
  const auto *denies = llvm::dyn_cast_or_null<clang::UnaryOperator>(use);
  const auto *both = llvm::dyn_cast_or_null<BinaryOperator>(use);
  return llvm::isa_and_nonnull<clang::ImplicitCastExpr>(load) &&
         (llvm::isa_and_nonnull<clang::IfStmt>(use) ||
          (call != nullptr && call->getCallee()->IgnoreParens() == load) ||
          (denies != nullptr && denies->getOpcode() == clang::UO_LNot) ||
          (both != nullptr && both->isLogicalOp()));
}

// Follows the bits of the f_mode of a file through a function of the VFS.
class ModeRunner : private PathRunner {
 public:
  explicit ModeRunner(int64_t opened)
      : PathRunner(kMaxSteps, /*counts=*/true), opened_(opened) {}

  // Why finish_open does not do what the header says; empty when it does.
  std::string WhyNotFinish(const FunctionDecl &finish_open) {
    for (const Outcome &one : From(finish_open)) {
      std::optional<bool> failed = one.state.Truth(one.returned);
      std::optional<bool> opened = IsOpened(one.state);
      if (!failed.has_value() || !opened.has_value() || *failed == *opened) {
        Refuse("it may return 0 for a file without the bit, or fail for one");
      }
    }
    return why_;
  }
  // The same of __fput.
  std::string WhyNotPut(const FunctionDecl &fput) {
    puts_ = true;
    From(fput);
    if (!releases_) {
      Refuse("it calls no release");
    }
    return why_;
  }

 private:
  // The ends of `f`, whose first parameter is the file.
  Outcomes From(const FunctionDecl &f) {
    const clang::FieldDecl *mode =
        FieldNamed(RecordOf(f.getParamDecl(0)->getType()), "f_mode");
    if (mode == nullptr) {
      Refuse("its first parameter has no f_mode");
      return {};
    }
    mode_ = OffsetOf(mode);
    State s;
    std::vector<Val> given;
    given.reserve(f.getNumParams());
    for (unsigned i = 0; i < f.getNumParams(); ++i) {
      given.push_back(s.New({.nonzero = true}));
    }
    // As who calls it has the file, it is known to the end.
    s.frames.push_back({.returned = given[0]});
    return Follow(&f, given, std::move(s));
  }
  Outcomes Follow(const FunctionDecl *absl_nonnull f,
                  const std::vector<Val> &given, State s) {
    Statements in;
    in.TraverseStmt(f->getBody());
    if (!OnlyLoadsAndAssigns(in.all)) {
      Refuse("it uses the mode of a file in a way that is not followed");
    }
    clang::ParentMap parents(f->getBody());
    if (!absl::c_all_of(in.all, [&](const clang::Stmt *absl_nonnull one) {
          return LeavesRelease(one, parents);
        })) {
      Refuse("it gives release to what is not followed");
    }
    return Run(f, given, std::move(s));
  }
  std::optional<bool> IsOpened(const State &s) const {
    std::optional<Val> held =
        s.Held({s.frames.front().returned.base, PlaceOfBit(mode_, opened_)}, 1);
    return held.has_value() ? s.Truth(*held) : std::nullopt;
  }

  void Refuse(std::string_view why) override {
    if (why_.empty()) {
      why_ = std::string(why);
    }
  }
  bool Refused() const override { return !why_.empty(); }
  std::string WhereOf(const FunctionDecl *absl_nonnull f) const override {
    return std::string(NameOf(f));
  }

  Val Load(State &s, const Val &address,
           const Expr *absl_nonnull lvalue) override;
  void Store(State &s, const Val &address, Val v,
             const Expr *absl_nonnull lvalue) override;
  Val Computed(State &s, const BinaryOperator *absl_nonnull e, const Val &v,
               const Val &left, const Val &right) override;
  Val Changed(State &s, const BinaryOperator *absl_nonnull e, const Val &v,
              const Val &left, const Val &right) override;
  // Where the mode is that `v` was loaded from; nothing where it is no file's
  // that is followed.
  static std::optional<PathCell> ModeOf(const State &s, const Val &v) {
    return v.kind == Kind::kPointer ? s.bases.at(v.base).from : std::nullopt;
  }
  // The bit `number` of the mode at `at`.
  static Val BitOf(State &s, PathCell at, int64_t number);
  // Has the bits of the mode at `at` that `mask` has be `to`.
  static void Put(State &s, PathCell at, int64_t mask, bool to);
  Outcomes Call(State s, const CallExpr *absl_nonnull e) override;
  void Assembly(State &s, const std::vector<Val> &given) override {
    s.Give(given);
  }
  void AssemblyOf(State &s, const clang::AsmStmt &assembly,
                  const std::vector<Val> &given) override;
  void Cleanup(State & /*s*/, const clang::VarDecl & /*var*/) override {}

  int64_t opened_;    // the number of the bit
  int64_t mode_ = 0;  // where the f_mode is in a file
  bool changed_ = false;
  std::string why_;
  bool puts_ = false;  // it runs __fput
  bool releases_ = false;
};

Val ModeRunner::Load(State &s, const Val &address,
                     const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kStatic) {
    return LoadStatic(address);
  }
  std::string name = NameOfLvalue(lvalue);
  bool is_followed = address.kind == Kind::kPointer;
  if (is_followed && name == kMode) {
    return s.New({.from = PathCell{address.base, address.n}, .field = name});
  }
  if (absl::c_linear_search(kHas, name)) {
    return s.New({.nonzero = true});
  }
  return is_followed && s.IsLocal(address.base)
             ? s.Held({address.base, address.n}, WidthOf(lvalue, Context()))
                   .value_or(s.New())
             : s.New();
}

Val ModeRunner::BitOf(State &s, PathCell at, int64_t number) {
  PathCell cell = {at.first, PlaceOfBit(at.second, number)};
  if (std::optional<Val> held = s.Held(cell, 1)) {
    return *held;
  }
  Val bit = s.New();
  s.Put(cell, 1, bit);
  return bit;
}

void ModeRunner::Put(State &s, PathCell at, int64_t mask, bool to) {
  for (int64_t number = 0; number < kModeBits; ++number) {
    if (((mask >> number) & 1) != 0) {
      s.Put({at.first, PlaceOfBit(at.second, number)}, 1, Val::Int(to ? 1 : 0));
    }
  }
}

void ModeRunner::Store(State &s, const Val &address, Val v,
                       const Expr *absl_nonnull lvalue) {
  if (NameOfLvalue(lvalue) == kMode) {
    if (std::exchange(changed_, false)) {
      return;
    }
    if (address.kind != Kind::kPointer || v.kind != Kind::kInt) {
      Refuse("it gives a file a mode that is not followed");
      return;
    }
    PathCell at = {address.base, address.n};
    Put(s, at, v.n, true);
    Put(s, at, ~v.n, false);
    return;
  }
  if (address.base < 0 || !s.IsLocal(address.base)) {
    return;
  }
  if (address.kind == Kind::kWithin) {
    s.Lose(address.base);
  } else {
    s.Put({address.base, address.n}, WidthOf(lvalue, Context()), v);
  }
}

// `f->f_mode & MASK`, of a MASK of one bit.
Val ModeRunner::Computed(State &s, const BinaryOperator *absl_nonnull e,
                         const Val &v, const Val &left, const Val & /*right*/) {
  std::optional<int64_t> mask = ModeAskedBy(*e, Context());
  std::optional<PathCell> at = ModeOf(s, left);
  if (!mask.has_value() || !at.has_value() ||
      !std::has_single_bit(static_cast<uint64_t>(*mask))) {
    return v;
  }
  Val bit = BitOf(s, *at, std::countr_zero(static_cast<uint64_t>(*mask)));
  return s.Truth(bit) == true ? Val::NonZero() : bit;
}

// `f->f_mode |= MASK`, and `&=`.
Val ModeRunner::Changed(State &s, const BinaryOperator *absl_nonnull e,
                        const Val &v, const Val &left, const Val &right) {
  if (NameOfLvalue(e->getLHS()) != kMode) {
    return v;
  }
  bool adds = e->getOpcode() == clang::BO_OrAssign;
  std::optional<int64_t> mask =
      right.kind == Kind::kInt ? right.n : ConstantOf(e->getRHS(), Context());
  std::optional<PathCell> at = ModeOf(s, left);
  if (!mask.has_value() || !at.has_value() ||
      (!adds && e->getOpcode() != clang::BO_AndAssign)) {
    Refuse("it changes the mode of a file in a way that is not followed");
    return v;
  }
  Put(s, *at, adds ? *mask : ~*mask, adds);
  changed_ = true;
  return v;
}

// The `tne` of MIPS traps where its operand is not 0.
void ModeRunner::AssemblyOf(State &s, const clang::AsmStmt &assembly,
                            const std::vector<Val> &given) {
  if (!given.empty() &&
      absl::StartsWith(llvm::cast<clang::GCCAsmStmt>(assembly).getAsmString(),
                       "tne $0, %0,")) {
    s.Learn(given[0], /*nonzero=*/false);
  }
  Assembly(s, given);
}

ModeRunner::Outcomes ModeRunner::Call(State s, const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const FunctionDecl *callee = e->getDirectCallee();
  std::string_view name = callee == nullptr ? "" : NameOf(callee);
  const FunctionDecl *body =
      callee == nullptr ? nullptr : callee->getDefinition();
  if (body != nullptr && absl::c_linear_search(kFollowed, name)) {
    return Follow(body, given, std::move(s));
  }
  std::string by = NameOfLvalue(e->getCallee()->IgnoreParenImpCasts());
  if (puts_ && callee == nullptr && by.empty()) {
    Refuse("it calls a pointer that it does not load from a field there");
  }
  if (by == kRelease) {
    releases_ = true;
    if (IsOpened(s) != true) {
      Refuse("it may call release for a file without the bit");
    }
  }
  Val returned;
  if (name == "__builtin_expect") {
    returned = given[0];
  } else if (name == "__builtin_constant_p") {
    returned = Val::Int(0);
  } else {
    s.Give(given);
    returned = s.New();
  }
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

// Whether `s` may change `bit` of the f_mode of a file.
bool Changes(const clang::Stmt *absl_nonnull s, int64_t bit,
             const clang::ASTContext &context) {
  const auto *e = llvm::dyn_cast<BinaryOperator>(s);
  if (e == nullptr || !e->isAssignmentOp() ||
      NameOfLvalue(e->getLHS()) != kMode) {
    return false;
  }
  std::optional<int64_t> mask = ConstantOf(e->getRHS(), context);
  bool keeps = mask.has_value() &&
               ((e->getOpcode() == clang::BO_OrAssign && (*mask & bit) == 0) ||
                (e->getOpcode() == clang::BO_AndAssign && (*mask & bit) != 0));
  return !keeps;
}

// Whether `f` calls finish_open.
bool CallsFinish(const FuseFunction &f) {
  return absl::c_any_of(f.stmts, [](const clang::Stmt *absl_nonnull s) {
    const FunctionDecl *callee = CalleeOf(s);
    return callee != nullptr && NameOf(callee) == "finish_open";
  });
}

}  // namespace

std::optional<int64_t> ModeAskedBy(const Expr &e,
                                   const clang::ASTContext &context) {
  const auto *binary = llvm::dyn_cast<BinaryOperator>(&e);
  return binary != nullptr && binary->getOpcode() == clang::BO_And &&
                 NameOfLvalue(binary->getLHS()->IgnoreParenImpCasts()) == kMode
             ? ConstantOf(binary->getRHS(), context)
             : std::nullopt;
}

OpenedFiles ReadOpenedFiles(const FuseProgram &fuse,
                            std::span<clang::ASTContext *const> callers) {
  if (absl::c_none_of(fuse.functions(),
                      [](const auto &f) { return CallsFinish(*f); })) {
    return {};
  }
  const FunctionDecl *finish_open = DefinitionOf("finish_open", callers);
  const FunctionDecl *fput = DefinitionOf("__fput", callers);
  if (finish_open == nullptr || fput == nullptr) {
    return {.refused = {"finish_open or __fput is not read"}};
  }
  OpenedFiles files;
  Statements asks;
  asks.TraverseStmt(finish_open->getBody());
  for (const clang::Stmt *absl_nonnull s : asks.all) {
    const auto *e = llvm::dyn_cast<Expr>(s);
    files.bit = files.bit != 0 || e == nullptr
                    ? files.bit
                    : ModeAskedBy(*e, finish_open->getASTContext()).value_or(0);
  }
  if (!std::has_single_bit(static_cast<uint64_t>(files.bit))) {
    return {.refused = {"finish_open asks for no one bit of f_mode"}};
  }
  int64_t number = std::countr_zero(static_cast<uint64_t>(files.bit));
  auto add = [&](std::string_view of, std::string_view why) {
    if (!why.empty()) {
      files.refused.insert(absl::StrCat(of, ": ", why));
    }
  };
  add("finish_open", ModeRunner(number).WhyNotFinish(*finish_open));
  add("__fput", ModeRunner(number).WhyNotPut(*fput));
  for (const auto &f : fuse.functions()) {
    if (!OnlyLoadsAndAssigns(f->stmts) ||
        absl::c_any_of(f->stmts, [&](const clang::Stmt *absl_nonnull s) {
          return Changes(s, files.bit, f->decl->getASTContext());
        })) {
      add(f->where, "it may change whether a file is opened");
    }
  }
  return files;
}

}  // namespace dcfs

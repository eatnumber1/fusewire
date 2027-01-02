// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/header_fields.h"

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/ParentMap.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/copy_ways.h"
#include "kernel/extract/kinds.h"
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
using clang::FieldDecl;
using clang::FunctionDecl;
using clang::MemberExpr;
using clang::Stmt;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

// As in references.h: one that no kernel comes near.
constexpr int kMaxSteps = 1'000'000;

// The arguments of a request, by the name of their base (PathBase::field).
constexpr std::string_view kArgs = "args";
constexpr std::string_view kLength = "fuse_in_header.len";

// ---- What is done with a header, as it is written ----

// The field of a header that `e` is, or the header.
struct HeaderPart {
  const Expr *absl_nonnull e;
  // Null for the header itself, or what it is in.
  const FieldDecl *absl_nullable field = nullptr;
};

// What `in`, the part of a request with its header, is used as.
HeaderPart PartOf(const MemberExpr *absl_nonnull in,
                  const clang::ParentMap &parents) {
  HeaderPart part = {.e = in};
  while (true) {
    const Stmt *up = parents.getParentIgnoreParens(part.e);
    const auto *member = llvm::dyn_cast_or_null<MemberExpr>(up);
    if (member == nullptr) {
      return part;
    }
    part.e = member;
    if (OwnerOf(FieldOf(member)) == "fuse_in_header") {
      part.field = FieldOf(member);
    }
  }
}

// Whether `use`, what has a header as it is, leaves it so: a load, or what asks
// its size.
bool Leaves(const Stmt *absl_nonnull use) {
  const auto *cast = llvm::dyn_cast<clang::CastExpr>(use);
  return llvm::isa<clang::UnaryExprOrTypeTraitExpr>(use) ||
         (cast != nullptr && cast->getCastKind() == clang::CK_LValueToRValue);
}

// Which functions of fs/fuse are given an address, by their parameters.
class Given {
 public:
  Given(const FuseProgram &program, const CopyWays &ways)
      : program_(program), ways_(ways) {}

  // Whether `call`, of `by`, which has `address` as an argument, only copies
  // from it: it calls fuse_copy_one, whose row `whole` says what it does with
  // it, with a copy state that is shown to copy to the daemon; or copy_to_user,
  // which changes nothing there; or a function of fs/fuse, whose uses of its
  // parameter are then to be asked for.
  bool Take(const FuseFunction &by, const Stmt *absl_nonnull call,
            const Stmt *absl_nonnull address);
  // Whether each use of `param` in its function is one that Take takes.
  bool IsOnlyGiven(const clang::ParmVarDecl *absl_nonnull param);

  // Those given it, each once.
  const std::vector<const clang::ParmVarDecl *> &all() const { return all_; }

 private:
  const FuseProgram &program_;
  const CopyWays &ways_;
  std::vector<const clang::ParmVarDecl *> all_;
};

bool Given::Take(const FuseFunction &by, const Stmt *absl_nonnull call,
                 const Stmt *absl_nonnull address) {
  const FunctionDecl *callee = CalleeOf(call);
  if (callee == nullptr) {
    return false;
  }
  auto arguments = llvm::cast<clang::CallExpr>(call)->arguments();
  auto at = absl::c_find_if(arguments, [&](const Expr *absl_nonnull one) {
    return one->IgnoreParenCasts() == address;
  });
  auto number = static_cast<unsigned>(at - arguments.begin());
  if (NameOf(callee) == "copy_to_user") {
    return number == 1;
  }
  if (NameOf(callee) == "fuse_copy_one") {
    const Expr *state = *arguments.begin();
    return number == 1 && ways_.Of(state, by) == CopyWays::kOut;
  }
  const FuseFunction *ours = program_.Ours(callee);
  if (ours == nullptr || number >= ours->decl->getNumParams()) {
    return false;
  }
  const clang::ParmVarDecl *param = ours->decl->getParamDecl(number);
  if (!absl::c_linear_search(all_, param)) {
    all_.push_back(param);
  }
  return true;
}

bool Given::IsOnlyGiven(const clang::ParmVarDecl *absl_nonnull param) {
  const FuseFunction *f =
      program_.Ours(llvm::cast<FunctionDecl>(param->getDeclContext()));
  clang::ParentMap parents(f->decl->getBody());
  return absl::c_all_of(f->stmts, [&](const Stmt *absl_nonnull one) {
    const auto *named = llvm::dyn_cast<clang::DeclRefExpr>(one);
    return named == nullptr || named->getDecl() != param ||
           Take(*f,
                parents.getParentIgnoreParenCasts(
                    const_cast<clang::DeclRefExpr *>(named)),
                named);
  });
}

// Whether `use`, of `by`, is the address of a header that is only copied from.
bool IsCopied(const FuseProgram &program, const CopyWays &ways,
              const FuseFunction &by, const Stmt *absl_nonnull use,
              const clang::ParentMap &parents) {
  const auto *address = llvm::dyn_cast<clang::UnaryOperator>(use);
  if (address == nullptr || address->getOpcode() != clang::UO_AddrOf) {
    return false;
  }
  Given given(program, ways);
  bool copied = given.Take(by,
                           parents.getParentIgnoreParenCasts(
                               const_cast<clang::UnaryOperator *>(address)),
                           address);
  for (size_t i = 0; copied && i < given.all().size(); ++i) {
    copied = given.IsOnlyGiven(given.all()[i]);
  }
  return copied;
}

// ---- How long a request says that it is ----

// `bytes`, and the size of some of the arguments of a request, by their
// numbers, in order.
struct Total {
  int64_t bytes = 0;
  std::vector<int> sizes = {};
};

// The name of the base that is `sum`, which SumNamed reads.
std::string NameOfSum(const Total &sum) {
  return absl::StrCat("sum+", sum.bytes, "+", absl::StrJoin(sum.sizes, "+"));
}

std::optional<Total> SumNamed(std::string_view name) {
  std::vector<std::string_view> parts =
      absl::StrSplit(name, '+', absl::SkipEmpty());
  Total sum;
  if (parts.size() < 2 || parts[0] != "sum" ||
      !absl::SimpleAtoi(parts[1], &sum.bytes)) {
    return std::nullopt;
  }
  for (std::string_view one : std::span(parts).subspan(2)) {
    if (int number = 0; absl::SimpleAtoi(one, &number)) {
      sum.sizes.push_back(number);
    }
  }
  return sum;
}

// Where what is followed is.
struct Layout {
  int64_t args = 0;      // in a request
  int64_t length = 0;    // the same
  int64_t in_args = 0;   // in its arguments
  int64_t argument = 0;  // the size of one of in_args
  int64_t size = 0;      // in one of them
  int64_t header = 0;    // the size of a header
  int count = 0;         // how many in_args has
};

// Nothing where a struct is not as it was known. `in` is the part of a request
// that has its header.
std::optional<Layout> LayoutOf(const FieldDecl *absl_nonnull in) {
  const FieldDecl *args = FieldNamed(in->getParent(), "args");
  const FieldDecl *header = FieldNamed(RecordOf(in->getType()), "h");
  const FieldDecl *in_args =
      args == nullptr ? nullptr
                      : FieldNamed(RecordOf(args->getType()), "in_args");
  const FieldDecl *length =
      header == nullptr ? nullptr
                        : FieldNamed(RecordOf(header->getType()), "len");
  if (in_args == nullptr || length == nullptr) {
    return std::nullopt;
  }
  const clang::ASTContext &context = in->getASTContext();
  const clang::ConstantArrayType *array =
      context.getAsConstantArrayType(in_args->getType());
  const FieldDecl *size =
      array == nullptr ? nullptr
                       : FieldNamed(RecordOf(array->getElementType()), "size");
  if (size == nullptr) {
    return std::nullopt;
  }
  return Layout{.args = OffsetOf(args),
                .length = OffsetOf(in) + OffsetOf(header) + OffsetOf(length),
                .in_args = OffsetOf(in_args),
                .argument = SizeOf(array->getElementType(), context),
                .size = OffsetOf(size),
                .header = SizeOf(header->getType(), context),
                .count = static_cast<int>(array->getSize().getZExtValue())};
}

// Runs a function that stores a length in a request with some arguments.
class LengthRunner : private PathRunner {
 public:
  LengthRunner(const FuseProgram &program, const Layout &layout, int arguments)
      : PathRunner(kMaxSteps, /*counts=*/true),
        program_(program),
        layout_(layout),
        arguments_(arguments) {}

  // Why a length that `f` stores may be another than of all; empty when none
  // is.
  std::string WhyNot(const FuseFunction &f);

 private:
  void Refuse(std::string_view why) override {
    why_ = absl::StrCat(NameOf(running_.back()), ": ", why);
  }
  bool Refused() const override { return !why_.empty(); }
  std::string WhereOf(const FunctionDecl *absl_nonnull f) const override {
    return std::string(NameOf(f));
  }

  Val Load(State &s, const Val &address,
           const Expr *absl_nonnull lvalue) override;
  void Store(State &s, const Val &address, Val v,
             const Expr *absl_nonnull lvalue) override;
  Outcomes Call(State s, const CallExpr *absl_nonnull e) override;
  void Assembly(State &s, const std::vector<Val> &given) override {
    s.Give(given);
  }
  void Cleanup(State & /*s*/, const clang::VarDecl & /*var*/) override {}
  std::optional<Val> Added(State &s, clang::BinaryOperatorKind op,
                           const Val &left, const Val &right) override;
  Val Narrowed(State &s, const Val &v, const Expr & /*from*/) override {
    std::optional<Total> sum = SumOf(s, v);
    return sum.has_value() && v.kind == Kind::kPointer
               ? s.New({.from = s.bases.at(v.base).from,
                        .field = NameOfSum(*sum)})
               : Val{};
  }

  // What `v` is, where it is a number or a sum.
  static std::optional<Total> SumOf(const State &s, const Val &v);
  // Whether `v` is the size of the header and of each argument of the request
  // whose length is at `length`.
  bool IsAll(const State &s, const Val &v, const PathCell &length) const;

  const FuseProgram &program_;
  const Layout &layout_;
  int arguments_;
  std::string why_;
};

std::optional<Total> LengthRunner::SumOf(const State &s, const Val &v) {
  if (v.kind == Kind::kInt) {
    return Total{.bytes = v.n};
  }
  return v.kind == Kind::kPointer && v.n == 0
             ? SumNamed(s.bases.at(v.base).field)
             : std::nullopt;
}

bool LengthRunner::IsAll(const State &s, const Val &v,
                         const PathCell &length) const {
  std::optional<Total> sum = SumOf(s, v);
  std::vector<int> all;
  absl::c_copy(std::views::iota(0, arguments_), std::back_inserter(all));
  if (!sum.has_value() || sum->bytes != layout_.header || sum->sizes != all) {
    return false;
  }
  PathCell args = {length.first, length.second - layout_.length + layout_.args};
  return arguments_ == 0 || s.bases.at(v.base).from == args;
}

Val LengthRunner::Load(State &s, const Val &address,
                       const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kStatic) {
    return LoadStatic(address);
  }
  if (address.kind != Kind::kPointer) {
    return s.New();
  }
  const PathBase &in = s.bases.at(address.base);
  if (s.IsLocal(address.base)) {
    return s.Held({address.base, address.n}, WidthOf(lvalue, Context()))
        .value_or(s.New());
  }
  std::string field = NameOfLvalue(lvalue);
  if (field == "fuse_req.args") {
    return s.New({.nonzero = true,
                  .from = PathCell{address.base, address.n},
                  .field = std::string(kArgs)});
  }
  if (in.field != kArgs) {
    return s.New();
  }
  if (field == "fuse_args.in_numargs") {
    return Val::Int(arguments_);
  }
  int64_t at = address.n - layout_.in_args - layout_.size;
  if (at < 0 || at % layout_.argument != 0) {
    return s.New();
  }
  int number = static_cast<int>(at / layout_.argument);
  return s.New({.from = in.from, .field = NameOfSum({.sizes = {number}})});
}

void LengthRunner::Store(State &s, const Val &address, Val v,
                         const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kPointer && s.IsLocal(address.base)) {
    s.Put({address.base, address.n}, WidthOf(lvalue, Context()),
          v.kind == Kind::kAny ? s.New() : v);
    return;
  }
  if (address.kind == Kind::kWithin && s.IsLocal(address.base)) {
    s.Lose(address.base);
    return;
  }
  std::string field = NameOfLvalue(lvalue);
  std::string_view owner = std::string_view(field).substr(0, field.find('.'));
  if (field == "fuse_req.args" || owner == "fuse_args" ||
      owner == "fuse_in_arg" || owner == "fuse_arg") {
    Refuse(absl::StrCat("it stores in ", field));
  }
  if (field == kLength && (address.kind != Kind::kPointer ||
                           !IsAll(s, v, {address.base, address.n}))) {
    Refuse(absl::StrCat("a length may not be the size of all, with ",
                        arguments_, " arguments"));
  }
}

PathRunner::Outcomes LengthRunner::Call(State s,
                                        const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const FuseFunction *ours = program_.Ours(e->getDirectCallee());
  if (ours != nullptr &&
      absl::c_any_of(ours->stmts, [](const Stmt *absl_nonnull one) {
        const auto *member = llvm::dyn_cast<MemberExpr>(one);
        return member != nullptr &&
               NameOfField(FieldOf(member)) == "fuse_arg.size";
      })) {
    return Run(ours->decl, given, std::move(s));
  }
  s.Give(given);
  Val returned = s.New();
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

std::optional<Val> LengthRunner::Added(State &s, clang::BinaryOperatorKind op,
                                       const Val &left, const Val &right) {
  std::optional<Total> to = SumOf(s, left);
  std::optional<Total> by = SumOf(s, right);
  if (op != clang::BO_Add || !to.has_value() || !by.has_value() ||
      (left.kind == Kind::kInt && right.kind == Kind::kInt)) {
    return std::nullopt;
  }
  auto from = [&](const Val &v) {
    return v.kind == Kind::kInt ? std::nullopt : s.bases.at(v.base).from;
  };
  std::optional<PathCell> of = from(left.kind == Kind::kInt ? right : left);
  if (left.kind != Kind::kInt && right.kind != Kind::kInt &&
      from(right) != of) {
    return std::nullopt;
  }
  to->bytes += by->bytes;
  absl::c_copy(by->sizes, std::back_inserter(to->sizes));
  absl::c_sort(to->sizes);
  return s.New({.from = of, .field = NameOfSum(*to)});
}

std::string LengthRunner::WhyNot(const FuseFunction &f) {
  State s;
  std::vector<Val> given;
  given.reserve(f.decl->getNumParams());
  for (unsigned i = 0; i < f.decl->getNumParams(); ++i) {
    given.push_back(s.New());
  }
  Run(f.decl, given, std::move(s));
  return why_;
}

// ---- The kernel ----

// What is stored in a field of a header by one function, in order.
struct Stored {
  const FieldDecl *absl_nonnull field;
  std::vector<std::string> as = {};
};

class Headers {
 public:
  Headers(std::string_view kernel, const FuseProgram &program)
      : kernel_(kernel), program_(program), ways_(program) {}

  std::vector<std::string> Rows() &&;

 private:
  void Read(const FuseFunction &f);
  // `f` uses `part` of a header in `use`.
  void Use(const FuseFunction &f, const HeaderPart &part,
           const Stmt *absl_nonnull use, const clang::ParentMap &parents,
           std::vector<Stored> &stored);
  void AddLength(const FuseFunction &f, const FieldDecl *absl_nonnull in);
  void NotDerived(const FuseFunction &f, std::string_view why) {
    Add(f, absl::StrCat("not derived: ", why));
  }
  void Add(const FuseFunction &f, std::string_view text) {
    rows_.push_back(absl::StrCat(kernel_, " ", f.where, " header ", text));
  }

  std::string kernel_;
  const FuseProgram &program_;
  CopyWays ways_;
  std::vector<std::string> rows_;
};

void Headers::Use(const FuseFunction &f, const HeaderPart &part,
                  const Stmt *absl_nonnull use, const clang::ParentMap &parents,
                  std::vector<Stored> &stored) {
  const clang::ASTContext &context = f.decl->getASTContext();
  const FieldDecl *field = part.field;
  const auto *assign = llvm::dyn_cast<BinaryOperator>(use);
  if (field != nullptr && assign != nullptr && assign->isAssignmentOp() &&
      assign->getLHS()->IgnoreParens() == part.e) {
    auto at = absl::c_find_if(
        stored, [&](const Stored &one) { return one.field == field; });
    if (at == stored.end()) {
      at = stored.insert(stored.end(), {.field = field});
    }
    at->as.push_back(
        absl::StrCat("`",
                     assign->isCompoundAssignmentOp()
                         ? absl::StrCat(assign->getOpcodeStr().str(), " ")
                         : "",
                     SourceText(*assign->getRHS(), context), "`"));
    return;
  }
  if (!Leaves(use) && !IsCopied(program_, ways_, f, use, parents)) {
    NotDerived(f, absl::StrCat("its header is used as `",
                               SourceText(*use, context), "`"));
  }
}

void Headers::AddLength(const FuseFunction &f,
                        const FieldDecl *absl_nonnull in) {
  std::optional<Layout> layout = LayoutOf(in);
  if (!layout.has_value()) {
    NotDerived(f, "a request is not as it was known");
    return;
  }
  for (int arguments = 0; arguments <= layout->count; ++arguments) {
    std::string why = LengthRunner(program_, *layout, arguments).WhyNot(f);
    if (!why.empty()) {
      NotDerived(f, why);
      return;
    }
  }
  Add(f, absl::StrCat("len is ", layout->header,
                      " and the size of each argument"));
}

void Headers::Read(const FuseFunction &f) {
  std::vector<const MemberExpr *> headers;
  for (const Stmt *s : f.stmts) {
    const auto *member = llvm::dyn_cast<MemberExpr>(s);
    if (member != nullptr && NameOfField(FieldOf(member)) == "fuse_req.in") {
      headers.push_back(member);
    }
  }
  if (headers.empty()) {
    return;
  }
  clang::ParentMap parents(f.decl->getBody());
  std::vector<Stored> stored;
  for (const MemberExpr *in : headers) {
    HeaderPart part = PartOf(in, parents);
    if (const Stmt *use = parents.getParentIgnoreParens(part.e)) {
      Use(f, part, use, parents, stored);
    }
  }
  for (const Stored &one : stored) {
    if (NameOfField(one.field) == kLength) {
      AddLength(f, FieldOf(headers.front()));
    } else {
      Add(f, absl::StrCat(one.field->getName().str(), " as ",
                          absl::StrJoin(one.as, " or ")));
    }
  }
}

std::vector<std::string> Headers::Rows() && {
  for (const auto &f : program_.functions()) {
    Read(*f);
  }
  if (rows_.empty()) {
    rows_.push_back(
        absl::StrCat(kernel_, " header not derived: nothing stores in one"));
  }
  return std::move(rows_);
}

}  // namespace

std::vector<std::string> HeaderRows(std::string_view kernel,
                                    std::span<clang::ASTContext *const> units,
                                    std::string_view root) {
  FuseProgram program(units, root);
  return Headers(kernel, program).Rows();
}

}  // namespace dcfs

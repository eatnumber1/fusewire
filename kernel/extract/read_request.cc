// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/read_request.h"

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
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_runner.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::CallExpr;
using clang::Expr;
using clang::FieldDecl;
using clang::FunctionDecl;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

// As in references.h: one that no kernel comes near.
constexpr int kMaxSteps = 1'000'000;
// More than any request has; a path that copies more is not followed.
constexpr size_t kMostCopies = 12;
constexpr int kFault = -14;  // EFAULT, for whatever a copy fails with

// The names of what is followed. The arguments of a request, or those that
// fuse_copy_args is given:
constexpr std::string_view kArgs = "args";
// The length in a request's header, and that of the one that was copied:
constexpr std::string_view kLength = "len";
constexpr std::string_view kLengthCopied = "len copied";
// The copy state:
constexpr std::string_view kState = "cs";
// What fuse_copy_args is told of zeroing:
constexpr std::string_view kZeroing = "zeroing";
// What a function that is not of fs/fuse returned:
constexpr std::string_view kResult = "result";
// The memory a request is in, once its header is copied, and once others were
// given the request:
constexpr std::string_view kSent = "sent";
constexpr std::string_view kGone = "gone";

// What is copied.
constexpr std::string_view kHeader = "in.h";
constexpr std::string_view kPages = "pages";
constexpr std::string_view kOther = "something else";
constexpr std::string_view kNotKnown =
    "a part of a request, or what is not known";

constexpr std::string_view kCopyArgs = "fuse_copy_args";
// Its parameter `numargs` (dev.c), after the state.
constexpr unsigned kNumberAt = 1;
// `argpages`.
constexpr unsigned kPagesAt = 2;
// `args`.
constexpr unsigned kArgsAt = 3;
// `zeroing`.
constexpr unsigned kZeroingAt = 4;
// How many it has.
constexpr unsigned kParameters = 5;

std::string Argument(int i) { return absl::StrCat("args[", i, "]"); }

// The name of the `bits` bits `at` bytes into the arguments.
std::string Loaded(int64_t at, int64_t bits) {
  return absl::StrCat(kArgs, "[", at, ":", bits, "]");
}

// Where in the structs of one kernel what a request has is.
struct Layout {
  int64_t args = 0;    // in the request
  int64_t header = 0;  // the same
  int64_t header_size = 0;
  int64_t length = 0;    // in the header
  int64_t in_args = 0;   // in `args`
  int64_t argument = 0;  // the size of one of in_args
  int64_t size = 0;      // in one of them
  int64_t value = 0;
  int64_t size_width = 0;  // in bits
  int64_t value_width = 0;
  int64_t request = 0;  // in the copy state
  int64_t request_width = 0;
  int count = 0;  // how many in_args has
};

// Nothing where a struct is not as it was known.
std::optional<Layout> LayoutOf(const clang::RecordDecl *absl_nullable state) {
  const FieldDecl *req = FieldNamed(state, "req");
  const clang::RecordDecl *request =
      req == nullptr ? nullptr : RecordOf(req->getType());
  const FieldDecl *in = FieldNamed(request, "in");
  const FieldDecl *args = FieldNamed(request, "args");
  if (in == nullptr || args == nullptr) {
    return std::nullopt;
  }
  const FieldDecl *header = FieldNamed(RecordOf(in->getType()), "h");
  const FieldDecl *in_args = FieldNamed(RecordOf(args->getType()), "in_args");
  if (header == nullptr || in_args == nullptr) {
    return std::nullopt;
  }
  const clang::ASTContext &context = state->getASTContext();
  const FieldDecl *length = FieldNamed(RecordOf(header->getType()), "len");
  const clang::ConstantArrayType *array =
      context.getAsConstantArrayType(in_args->getType());
  if (length == nullptr || array == nullptr) {
    return std::nullopt;
  }
  const clang::RecordDecl *argument = RecordOf(array->getElementType());
  const FieldDecl *size = FieldNamed(argument, "size");
  const FieldDecl *value = FieldNamed(argument, "value");
  if (size == nullptr || value == nullptr) {
    return std::nullopt;
  }
  return Layout{.args = OffsetOf(args),
                .header = OffsetOf(in) + OffsetOf(header),
                .header_size = SizeOf(header->getType(), context),
                .length = OffsetOf(length),
                .in_args = OffsetOf(in_args),
                .argument = SizeOf(array->getElementType(), context),
                .size = OffsetOf(size),
                .value = OffsetOf(value),
                .size_width = WidthOf(size),
                .value_width = WidthOf(value),
                .request = PlaceOf(req),
                .request_width = WidthOf(req),
                .count = static_cast<int>(array->getSize().getZExtValue())};
}

// A request, as far as what is copied turns on it.
struct Shape {
  int arguments = 0;
  bool pages = false;
  bool alone = false;  // fuse_copy_args is run by itself
};

class ReadRunner : private PathRunner {
 public:
  ReadRunner(const FuseProgram &program, const Layout &layout, Shape shape)
      : PathRunner(kMaxSteps, /*counts=*/true),
        program_(program),
        layout_(layout),
        shape_(shape) {}

  // Why `f` may not copy all of a request; empty when it does.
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
    GiveOthers(s, given);
  }
  void Cleanup(State &s, const clang::VarDecl & /*var*/) override {
    GiveOthers(s, {});
  }
  // What a call returned stays that.
  Val Narrowed(State &s, const Val &v, const Expr & /*from*/) override {
    return v.kind == Kind::kPointer && s.bases.at(v.base).field == kResult
               ? s.New({.field = std::string(kResult)})
               : Val{};
  }

  std::vector<Val> ArgumentsOf(State &s, const FuseFunction &f) const;
  // Others have `given` from here on.
  void GiveOthers(State &s, const std::vector<Val> &given) const;
  // Whether the `size` bytes of the header at `from` are all of it, and of the
  // first request that is sent; that is the one that is, then.
  bool SendHeader(State &s, const Val &from, const Val &size) const;
  // Whether the `size` bytes at `from`, of the type of `e`, are all of a part
  // of a message that is no request: a header that a function made, with an
  // opcode that is always the same, or, after one, a struct that it made or
  // that a FORGET has.
  bool IsOfAnother(const State &s, const Val &from, const Val &size,
                   const Expr *absl_nonnull e) const;
  // What `size` bytes at `from`, of the type of `e`, are.
  std::string WhatIs(State &s, const Val &from, const Val &size,
                     const Expr *absl_nonnull e) const;
  // Whether fuse_copy_folios, which is given `given`, copies the pages of the
  // request that is sent, all of them.
  bool IsPages(const State &s, const std::vector<Val> &given) const;
  // Whether `v` is the field of the arguments that `name` names, those of the
  // request that is sent.
  bool IsOfArgs(const State &s, const Val &v, const std::string &name) const;
  Outcomes Copy(State s, const Val &state, const std::string &what);
  // What is to be copied, in order.
  std::vector<std::string> All() const;
  // What a path that ends so must not do; empty for none.
  std::string Wrong(const Outcome &end) const;

  const FuseProgram &program_;
  Layout layout_;
  Shape shape_;
  std::string why_;
};

// What the memory of a request that is `at` bytes into it is called once its
// header is copied.
std::string SentAt(int64_t at) { return absl::StrCat(kSent, "+", at); }

// A request was changed, and it may be any: what was loaded of one is of
// before.
void AnotherRequest(State &s) {
  for (auto &[id, b] : s.bases) {
    if (b.field.starts_with(kSent)) {
      b.field = kGone;
    } else if (b.field != kLengthCopied && b.from.has_value()) {
      b.field.clear();
    }
  }
}

Val ReadRunner::Load(State &s, const Val &address,
                     const Expr *absl_nonnull lvalue) {
  int64_t width = WidthOf(lvalue, Context());
  if (address.kind == Kind::kPointer) {
    if (std::optional<Val> known = s.Held({address.base, address.n}, width)) {
      return *known;
    }
  }
  if (address.kind == Kind::kStatic) {
    return LoadStatic(address);
  }
  std::string field = NameOfLvalue(lvalue);
  if (field == "fuse_args.in_numargs") {
    return Val::Int(shape_.arguments);
  }
  if (field == "fuse_args.in_pages") {
    return Val::Int(shape_.pages ? 1 : 0);
  }
  if (address.kind != Kind::kPointer || s.IsLocal(address.base)) {
    return s.New();
  }
  if (field == "fuse_req.args") {
    return s.New({.nonzero = true,
                  .from = PathCell{address.base, address.n - layout_.args},
                  .field = std::string(kArgs)});
  }
  if (field == "fuse_in_header.len") {
    PathCell request = {address.base,
                        address.n - layout_.header - layout_.length};
    bool copied = s.bases.at(address.base).field == SentAt(request.second);
    return s.New({.from = request,
                  .field = std::string(copied ? kLengthCopied : kLength)});
  }
  const PathBase &in = s.bases.at(address.base);
  if (in.field == kArgs) {
    return s.New({.from = in.from, .field = Loaded(address.n, width)});
  }
  return s.New();
}

void ReadRunner::Store(State &s, const Val &address, Val v,
                       const Expr *absl_nonnull lvalue) {
  if (address.kind != Kind::kPointer && address.kind != Kind::kWithin) {
    s.DropShared();
    return;
  }
  bool local = s.IsLocal(address.base);
  std::string name = NameOfLvalue(lvalue);
  std::string_view owner = std::string_view(name).substr(0, name.find('.'));
  if (!local && (name == "fuse_req.args" || owner == "fuse_args" ||
                 owner == "fuse_in_arg" || owner == "fuse_in_header" ||
                 s.bases.at(address.base).field == kArgs)) {
    AnotherRequest(s);
  }
  s.EraseCells([&](const auto &cell) {
    int base = cell.first.first;
    return base != address.base && !local && s.IsShared(base);
  });
  if (address.kind == Kind::kWithin) {
    s.Lose(address.base);
    return;
  }
  s.Put({address.base, address.n}, WidthOf(lvalue, Context()),
        v.kind == Kind::kAny ? s.New() : v);
}

void ReadRunner::GiveOthers(State &s, const std::vector<Val> &given) const {
  for (int base : s.Give(given)) {
    const PathBase &b = s.bases.at(base);
    if (b.field == kArgs && b.from.has_value()) {
      s.bases.at(b.from->first).field = kGone;
    }
    if (!s.IsShared(base)) {
      s.Lose(base);
    }
  }
  // The header is of the request itself.
  for (const Val &v : given) {
    if (v.kind == Kind::kPointer &&
        s.bases.at(v.base).field == SentAt(v.n - layout_.header)) {
      s.bases.at(v.base).field = kGone;
    }
  }
  s.DropShared();
}

bool ReadRunner::IsOfArgs(const State &s, const Val &v,
                          const std::string &name) const {
  if (v.kind != Kind::kPointer || v.n != 0) {
    return false;
  }
  const PathBase &b = s.bases.at(v.base);
  if (b.field != name || shape_.alone) {
    return b.field == name;
  }
  return b.from.has_value() &&
         s.bases.at(b.from->first).field == SentAt(b.from->second);
}

bool ReadRunner::SendHeader(State &s, const Val &from, const Val &size) const {
  std::string &field = s.bases.at(from.base).field;
  if (!field.empty() || s.IsLocal(from.base) || size.kind != Kind::kInt ||
      size.n != layout_.header_size) {
    return false;
  }
  PathCell request = {from.base, from.n - layout_.header};
  field = SentAt(request.second);
  for (auto &[id, b] : s.bases) {
    if (b.field == kLength && b.from == request) {
      b.field = kLengthCopied;
    }
  }
  return true;
}

bool ReadRunner::IsOfAnother(const State &s, const Val &from, const Val &size,
                             const Expr *absl_nonnull e) const {
  clang::QualType type = e->IgnoreParenCasts()->getType();
  if (!type->isPointerType() || from.n != 0 || size.kind != Kind::kInt ||
      size.n != SizeOf(type->getPointeeType(), Context())) {
    return false;
  }
  bool begun = !s.copied.empty() && s.copied.back() == kOther;
  if (IsRecord(type, "fuse_forget_one")) {
    return begun;
  }
  const clang::RecordDecl *record = RecordOf(type);
  if (record == nullptr || !s.IsLocal(from.base)) {
    return false;
  }
  if (IsRecord(type, "fuse_in_header")) {
    // That of a request has any opcode.
    const FieldDecl *opcode = FieldNamed(record, "opcode");
    return opcode != nullptr &&
           s.Held({from.base, PlaceOf(opcode)}, WidthOf(opcode))
                   .value_or(Val{})
                   .kind == Kind::kInt;
  }
  std::string_view name = record->getName();
  return begun && name.starts_with("fuse_") && name.ends_with("_in");
}

std::string ReadRunner::WhatIs(State &s, const Val &from, const Val &size,
                               const Expr *absl_nonnull e) const {
  if (from.kind != Kind::kPointer) {
    return std::string(kNotKnown);
  }
  if (IsOfAnother(s, from, size, e)) {
    return std::string(kOther);
  }
  if (IsRecord(e->IgnoreParenCasts()->getType(), "fuse_in_header")) {
    return std::string(SendHeader(s, from, size) ? kHeader : kNotKnown);
  }
  for (int i = 0; i < shape_.arguments; ++i) {
    int64_t at = (shape_.alone ? 0 : layout_.in_args) + (i * layout_.argument);
    if (IsOfArgs(s, from, Loaded(at + layout_.value, layout_.value_width)) &&
        IsOfArgs(s, size, Loaded(at + layout_.size, layout_.size_width))) {
      return Argument(i);
    }
  }
  return std::string(kNotKnown);
}

bool ReadRunner::IsPages(const State &s, const std::vector<Val> &given) const {
  // The last argument's size is how many bytes the pages have.
  int64_t last = (shape_.alone ? 0 : layout_.in_args) +
                 ((shape_.arguments - 1) * layout_.argument);
  if (!IsOfArgs(s, given[1], Loaded(last + layout_.size, layout_.size_width))) {
    return false;
  }
  const Val &zeroing = given[2];
  if (shape_.alone) {
    return zeroing.kind == Kind::kPointer &&
           s.bases.at(zeroing.base).field == kZeroing;
  }
  Val request = s.Held({given[0].base, layout_.request}, layout_.request_width)
                    .value_or(Val{});
  return zeroing.IsZero() && request.kind == Kind::kPointer &&
         s.bases.at(request.base).field == SentAt(request.n);
}

ReadRunner::Outcomes ReadRunner::Copy(State s, const Val &state,
                                      const std::string &what) {
  if (what == kNotKnown) {
    Refuse(absl::StrCat("it copies ", what));
  }
  if (!Refused() && (state.n != 0 || s.bases.at(state.base).field != kState)) {
    Refuse("it copies to another state than its own");
  }
  if (Refused()) {
    return {};
  }
  // It stores in the state, but not which request that has.
  PathCell request = {state.base, layout_.request};
  std::optional<Val> had = s.Held(request, layout_.request_width);
  s.Lose(state.base);
  s.Put(request, layout_.request_width, had.value_or(Val{}));
  s.DropShared();
  Outcomes out;
  out.push_back({.state = s, .returned = Val::Int(kFault)});
  // Of the messages that are no request it is of no use how many parts.
  if (what != kOther || s.copied.empty() || s.copied.back() != kOther) {
    s.copied.push_back(what);
  }
  out.push_back({.state = std::move(s), .returned = Val::Int(0)});
  return out;
}

ReadRunner::Outcomes ReadRunner::Call(State s, const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const FunctionDecl *callee = e->getDirectCallee();
  std::string_view name = callee == nullptr ? "" : NameOf(callee);
  bool pages = name == "fuse_copy_pages" || name == "fuse_copy_folios";
  if (pages || name == "fuse_copy_one") {
    std::string what;
    if (given[0].kind != Kind::kPointer || s.copied.size() == kMostCopies) {
      Refuse("it copies to a state, or as often, as is not followed");
    } else if (pages) {
      what = IsPages(s, given) ? kPages : kNotKnown;
    } else {
      what = WhatIs(s, given[1], given[2], e->getArg(1));
    }
    return Copy(std::move(s), given[0], what);
  }
  if (const FuseFunction *ours = program_.Ours(callee)) {
    return Run(ours->decl, given, std::move(s));
  }
  Outcomes out;
  if (name == "__builtin_expect") {
    out.push_back({.state = std::move(s), .returned = given[0]});
    return out;
  }
  GiveOthers(s, given);
  Val returned = s.New({.field = std::string(kResult)});
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

std::vector<Val> ReadRunner::ArgumentsOf(State &s,
                                         const FuseFunction &f) const {
  std::vector<Val> arguments;
  for (const clang::ParmVarDecl *parameter : f.decl->parameters()) {
    if (IsRecord(parameter->getType(), "fuse_copy_state")) {
      // Nobody else has it.
      arguments.push_back(
          s.New({.nonzero = true, .own = true, .field = std::string(kState)}));
    } else {
      arguments.push_back(s.New());
    }
  }
  if (shape_.alone) {
    arguments[kNumberAt] = Val::Int(shape_.arguments);
    arguments[kPagesAt] = Val::Int(shape_.pages ? 1 : 0);
    arguments[kArgsAt] = s.New({.nonzero = true, .field = std::string(kArgs)});
    arguments[kZeroingAt] = s.New({.field = std::string(kZeroing)});
  }
  return arguments;
}

std::vector<std::string> ReadRunner::All() const {
  std::vector<std::string> all;
  if (!shape_.alone) {
    all.emplace_back(kHeader);
  }
  for (int i = 0; i < shape_.arguments; ++i) {
    all.push_back(shape_.pages && i == shape_.arguments - 1
                      ? std::string(kPages)
                      : Argument(i));
  }
  return all;
}

std::string ReadRunner::Wrong(const Outcome &end) const {
  const std::vector<std::string> &copied = end.state.copied;
  const Val &returned = end.returned;
  if (returned.kind == Kind::kInt && returned.n < 0) {
    return "";
  }
  // Of a message that is no request, or of none, it is not known what it says:
  // it must be no length of a request, and of none what a call failed with.
  std::string_view name;
  if (returned.kind == Kind::kPointer && returned.n == 0) {
    name = end.state.bases.at(returned.base).field;
  }
  bool says = shape_.alone ? returned.IsZero() : name == kLengthCopied;
  if (copied == All() && says) {
    return "";
  }
  bool other = copied == std::vector<std::string>{std::string(kOther)};
  if (!shape_.alone &&
      ((other && name != kLength) || (copied.empty() && name == kResult))) {
    return "";
  }
  return absl::StrCat("it copies ",
                      copied.empty() ? "nothing" : absl::StrJoin(copied, ", "),
                      says ? "" : ", and does not say how much");
}

std::string ReadRunner::WhyNot(const FuseFunction &f) {
  State s;
  std::vector<Val> arguments = ArgumentsOf(s, f);
  bool copies = false;
  for (const Outcome &end : Run(f.decl, arguments, std::move(s))) {
    if (std::string wrong = Wrong(end); !wrong.empty()) {
      return wrong;
    }
    copies = copies || shape_.alone ||
             absl::c_linear_search(end.state.copied, kHeader);
  }
  return why_.empty() && !copies ? "it copies none" : why_;
}

// ---- The functions ----

const clang::RecordDecl *absl_nullable StateOf(const FuseFunction &f) {
  for (const clang::ParmVarDecl *parameter : f.decl->parameters()) {
    if (IsRecord(parameter->getType(), "fuse_copy_state")) {
      return RecordOf(parameter->getType())->getDefinition();
    }
  }
  return nullptr;
}

// Whether `f` has what a request sends.
bool HasArguments(const FuseFunction &f) {
  return absl::c_any_of(f.stmts, [&](const clang::Stmt *absl_nonnull s) {
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
    std::string name = member == nullptr ? "" : NameOfField(FieldOf(member));
    return name == "fuse_args.in_numargs" || name == "fuse_args.in_pages" ||
           name == "fuse_args.in_args";
  });
}

// Whether the parameters of `f`, fuse_copy_args, are as they were known.
bool IsAsKnown(const FunctionDecl *absl_nonnull f) {
  if (f->getNumParams() != kParameters ||
      !IsRecord(f->getParamDecl(0)->getType(), "fuse_copy_state")) {
    return false;
  }
  for (unsigned i = 1; i < kParameters; ++i) {
    clang::QualType type = f->getParamDecl(i)->getType();
    if (i == kArgsAt ? !IsRecord(type, "fuse_arg") : !type->isIntegerType()) {
      return false;
    }
  }
  return true;
}

// Whether `f` says that a copy state leaves the pages out.
bool Skips(const FuseFunction &f) {
  return absl::c_any_of(f.stmts, [](const clang::Stmt *absl_nonnull s) {
    const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
    return assign != nullptr && assign->isAssignmentOp() &&
           NameOfLvalue(assign->getLHS()) == "fuse_copy_state.skip_folio_copy";
  });
}

// Whether the state that `f` is given, or one it goes on with, may say so.
bool MaySkip(const FuseProgram &program, const FuseFunction &f) {
  absl::flat_hash_set<const FuseFunction *> led = program.LedToBy(f);
  return absl::c_any_of(program.functions(), [&](const auto &one) {
    return Skips(*one) &&
           (led.contains(one.get()) || program.LedToBy(*one).contains(&f));
  });
}

// Why `f` does not copy each request; empty when it does.
std::string WhyNot(const FuseProgram &program, const FuseFunction &f,
                   bool alone) {
  std::optional<Layout> layout = LayoutOf(StateOf(f));
  if (!layout.has_value() || (alone && !IsAsKnown(f.decl))) {
    return "a request, or a parameter, is not as it was known";
  }
  if (!alone && MaySkip(program, f)) {
    return "the state may leave the pages out";
  }
  for (int arguments = 0; arguments <= layout->count; ++arguments) {
    for (bool pages : {false, true}) {
      Shape shape = {.arguments = arguments, .pages = pages, .alone = alone};
      std::string why = ReadRunner(program, *layout, shape).WhyNot(f);
      if (!why.empty()) {
        return absl::StrCat("of ", arguments, " arguments",
                            pages ? " with pages" : "", ": ", why);
      }
    }
  }
  return "";
}

}  // namespace

std::vector<std::string> ReadRequestRows(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::string_view root) {
  FuseProgram program(units, root);
  std::vector<std::string> rows;
  for (const auto &f : program.functions()) {
    bool alone = NameOf(f->decl) == kCopyArgs;
    if (!alone && (StateOf(*f) == nullptr || !HasArguments(*f))) {
      continue;
    }
    std::string why = WhyNot(program, *f, alone);
    if (!why.empty()) {
      rows.push_back(absl::StrCat(kernel, " ", f->where,
                                  " not derived: how much of a request it "
                                  "copies: ",
                                  why));
    } else if (alone) {
      rows.push_back(absl::StrCat(
          kernel, " whole ", f->where,
          " | the size of each argument at its value, in order, the last by "
          "pages with argpages, or fails"));
    } else {
      rows.push_back(absl::StrCat(
          kernel, " read ", f->where,
          " | in.h | in_args, in order, the last by pages with in_pages | "
          "returns in.h.len, or fails"));
    }
  }
  return rows;
}

}  // namespace dcfs

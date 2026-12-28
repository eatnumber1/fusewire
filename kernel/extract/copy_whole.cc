// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/copy_whole.h"

#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_runner.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/read_functions.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::CallExpr;
using clang::Expr;
using clang::FunctionDecl;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

constexpr int kMaxSteps = 1'000'000;

// The names of what is followed. The first byte that is not copied yet, and how
// many there are:
constexpr std::string_view kNext = "next";
constexpr std::string_view kLeft = "left";
// What a name has before it where that is of before the last copy, and how many
// bytes that took:
constexpr std::string_view kOld = "old ";
constexpr std::string_view kOldLeft = "old left";
constexpr std::string_view kTaken = "taken";
// A number that is no more than what is left, which follows where it has a
// name:
constexpr std::string_view kFits = "fits ";
// Whether what is left is less than, or no more than, such a number, which is
// where `from` is:
constexpr std::string_view kIsLess = "is less";
// Whether the number is less than, or no more than, what is left:
constexpr std::string_view kIsMore = "is more";
// The page of which some is copied, where in it kNext is, and the address of
// its start:
constexpr std::string_view kPage = "page";
constexpr std::string_view kNextAt = "next at";
constexpr std::string_view kMapped = "mapped";

// The names of the memory that leads to those: the copy state, its request and
// that one's arguments, with the arrays of its pages and of where in them the
// bytes are, and the memory that has the page.
constexpr std::string_view kState = "/state";
constexpr std::string_view kRequest = "/request";
constexpr std::string_view kArguments = "/arguments";
constexpr std::string_view kPages = "/pages";
constexpr std::string_view kPlaces = "/places";
constexpr std::string_view kHolder = "/holder";
constexpr std::string_view kNumber = "/number";  // how many pages it has
// What the state has: its page, the address of that one's start, where in it
// the next byte goes, the address of that, and how much room is left:
constexpr std::string_view kStatePage = "@page";
constexpr std::string_view kStateMapped = "@mapped";
constexpr std::string_view kSpot = "@spot";
constexpr std::string_view kSpotAt = "@spot at";
constexpr std::string_view kRoom = "@room";
// And of what the arrays have, before the number of the page.
constexpr std::string_view kPageOf = "page ";
constexpr std::string_view kOffsetOf = "offset ";
constexpr std::string_view kLengthOf = "length ";

// What PathState::copied has once nothing is left, before the length that what
// is left is no more than, and for each page that was copied.
constexpr std::string_view kAll = "all";
constexpr std::string_view kWithin = "within ";
constexpr std::string_view kOne = "one";
// The same for each of kSpot and kRoom that does not say yet what was copied.
constexpr std::string_view kStale = "stale ";

// The most pages a request is run with.
constexpr int kMostPages = 3;

// How a copy is run.
struct Way {
  bool write = false;                       // to the daemon
  bool skips = false;                       // skip_folio_copy
  bool zeroing = false;                     // the rest of a page is cleared
  std::optional<int> pages = std::nullopt;  // of the request, where it counts
};

// The name of what `v` is; empty for none.
std::string_view NameOfValue(const State &s, const Val &v) {
  return v.kind == Kind::kPointer && v.n == 0
             ? std::string_view(s.bases.at(v.base).field)
             : "";
}

// Whether `name` is of what a copy is of, and not of what leads there.
bool IsFollowed(std::string_view name) {
  return !name.empty() && !name.starts_with('/') && !name.starts_with('@');
}

bool IsMemcpy(std::string_view name) {
  return name == "memcpy" || name == "__builtin_memcpy";
}

bool IsAnyOf(std::string_view name,
             std::initializer_list<std::string_view> all) {
  return absl::c_linear_search(all, name);
}

bool Has(const State &s, std::string_view event) {
  return absl::c_linear_search(s.copied, event);
}

// Whether `size` is the less of what is left and `room`, or either.
bool IsPartOf(const State &s, const Val &size, std::string_view room) {
  std::string_view by = NameOfValue(s, size);
  return by == absl::StrCat(kFits, room) ||
         (by == kLeft && Has(s, absl::StrCat(kWithin, room)));
}

// What a function of the kernel's that has a body here that is `return NUMBER;`
// returns.
std::optional<int64_t> OnlyReturns(const FunctionDecl *absl_nullable f) {
  const auto *body = f == nullptr || !f->hasBody()
                         ? nullptr
                         : llvm::dyn_cast<clang::CompoundStmt>(f->getBody());
  const auto *only =
      body == nullptr || body->size() != 1
          ? nullptr
          : llvm::dyn_cast<clang::ReturnStmt>(body->body_front());
  return only == nullptr || only->getRetValue() == nullptr
             ? std::nullopt
             : ConstantOf(only->getRetValue(), f->getASTContext());
}

// Where the pointer that `lvalue`, at `n`, goes by is: `x` of `x->a.b`.
int64_t StartOf(const Expr *absl_nonnull lvalue, int64_t n) {
  const Expr *e = lvalue->IgnoreParens();
  while (const clang::MemberExpr *member = MemberOf(e)) {
    n -= PlaceOf(FieldOf(member));
    if (member->isArrow()) {
      break;
    }
    e = member->getBase()->IgnoreParens();
  }
  return n;
}

// Where in the struct that `lvalue` is of a request's arguments are.
int64_t ArgumentsIn(const Expr *absl_nonnull lvalue) {
  const clang::MemberExpr *member = MemberOf(lvalue);
  while (member != nullptr && !member->isArrow()) {
    member = MemberOf(member->getBase()->IgnoreParens());
  }
  const clang::FieldDecl *args =
      member == nullptr
          ? nullptr
          : FieldNamed(RecordOf(member->getBase()->getType()), "args");
  return args == nullptr ? 0 : OffsetOf(args);
}

class CopyRunner : private PathRunner {
 public:
  // `pages`: the functions that copy a page's bytes, which are not run.
  CopyRunner(const FuseProgram &program, Way way,
             absl::btree_set<std::string> pages)
      : PathRunner(kMaxSteps, /*counts=*/true),
        program_(program),
        way_(way),
        pages_(std::move(pages)) {}

  // Why `f`, which is given `arguments`, may return 0 with some left; empty
  // when it does not.
  std::string WhyNot(const FuseFunction &f, State s,
                     const std::vector<Val> &arguments);
  // The functions that copy, with the parameter that leads to the bytes.
  const absl::btree_map<std::string, unsigned> &copiers() const {
    return copiers_;
  }

 private:
  void Refuse(std::string_view why) override {
    if (why_.empty()) {
      why_ = absl::StrCat(NameOf(running_.back()), ": ", why);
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
  Outcomes Call(State s, const CallExpr *absl_nonnull e) override;
  void Assembly(State &s, const std::vector<Val> &given) override {
    Lose(s, given);
  }
  void Cleanup(State &s) override { Lose(s, {}); }
  std::optional<Val> Added(State &s, clang::BinaryOperatorKind op,
                           const Val &left, const Val &right) override;
  std::optional<Val> Ordered(State &s,
                             const clang::BinaryOperator *absl_nonnull e,
                             const Val &left, const Val &right) override;
  void Learned(State &s, const Val &v, bool nonzero) override;

  // What the state, `lvalue`, says of the way.
  std::optional<Val> OfState(const Expr *absl_nonnull lvalue) const;
  // The name of `lvalue`, which is `n` bytes into what `in` names.
  std::string NameIn(std::string_view in, int64_t n,
                     const Expr *absl_nonnull lvalue) const;
  std::string NameInArray(std::string_view in, int64_t n,
                          const Expr *absl_nonnull lvalue) const;
  // What is given `given` stores where that leads.
  static void Lose(State &s, const std::vector<Val> &given);
  // `size` bytes, no more than are left, were taken.
  static void Take(State &s, const Val &size);
  // memcpy of `size` bytes between `to` and `from`.
  void Copy(State &s, const Val &to, const Val &from, const Val &size);
  // The pipe is given what the buffer has whose length, `lvalue`, is at
  // `length`.
  void GivePipe(State &s, const Val &length,
                const clang::MemberExpr *absl_nonnull lvalue);
  // A function of pages_, which is given `given`.
  Outcomes CopyPage(State s, const std::vector<Val> &given);
  // A function that is not run.
  Val CallOther(State &s, const FunctionDecl *absl_nullable callee,
                const std::vector<Val> &given);
  // Whether `f`, or what it calls, copies bytes.
  bool LeadsToACopy(const FuseFunction &f) const;
  // Notes that the function that runs copies what its caller gave it.
  void NoteCopier(const State &s);

  const FuseProgram &program_;
  Way way_;
  absl::btree_set<std::string> pages_;
  absl::btree_map<std::string, unsigned> copiers_;
  std::string why_;
};

std::optional<Val> CopyRunner::OfState(const Expr *absl_nonnull lvalue) const {
  std::string field = NameOfLvalue(lvalue);
  if (field == "fuse_copy_state.write") {
    return Val::Int(way_.write ? 1 : 0);
  }
  if (field == "fuse_copy_state.skip_folio_copy") {
    return Val::Int(way_.skips ? 1 : 0);
  }
  return IsAnyOf(field,
                 {"fuse_copy_state.move_pages", "fuse_copy_state.move_folios"})
             ? std::optional(Val::Int(0))
             : std::nullopt;
}

// Of the arrays: what the page that `n` is of has there.
std::string CopyRunner::NameInArray(std::string_view in, int64_t n,
                                    const Expr *absl_nonnull lvalue) const {
  int64_t pointer = SizeOf(Context().VoidPtrTy, Context());
  if (in == kPages) {
    return lvalue->getType()->isPointerType() && n % pointer == 0
               ? absl::StrCat(kPageOf, n / pointer)
               : "";
  }
  const clang::MemberExpr *member = MemberOf(lvalue);
  const clang::RecordDecl *record =
      member == nullptr ? nullptr : RecordOf(member->getBase()->getType());
  if (record == nullptr || record->getDefinition() == nullptr) {
    return "";
  }
  int64_t start = n - PlaceOf(FieldOf(member));
  clang::QualType base = member->getBase()->getType();
  int64_t size =
      SizeOf(member->isArrow() ? base->getPointeeType() : base, Context());
  if (start % size != 0) {
    return "";
  }
  std::string_view field = FieldOf(member)->getName();
  if (field == "offset") {
    return absl::StrCat(kOffsetOf, start / size);
  }
  return field == "length" ? absl::StrCat(kLengthOf, start / size) : "";
}

std::string CopyRunner::NameIn(std::string_view in, int64_t n,
                               const Expr *absl_nonnull lvalue) const {
  if (in == kPages || in == kPlaces) {
    return NameInArray(in, n, lvalue);
  }
  if (in == kHolder) {
    return n == 0 && lvalue->getType()->isPointerType() ? std::string(kPage)
                                                        : "";
  }
  const clang::MemberExpr *member = MemberOf(lvalue);
  if (member == nullptr ||
      StartOf(lvalue, n) != (in == kArguments ? -ArgumentsIn(lvalue) : 0)) {
    return "";
  }
  // The memory, a field of it, and the name of what that leads to.
  using Leads =
      std::tuple<std::string_view, std::string_view, std::string_view>;
  static constexpr auto kLeads = std::to_array<Leads>({
      {kState, "req", kRequest},
      {kState, "pg", kStatePage},
      {kState, "offset", kSpot},
      {kState, "len", kRoom},
      {kRequest, "args", kArguments},
      {kArguments, "pages", kPages},
      {kArguments, "folios", kPages},
      {kArguments, "descs", kPlaces},
      {kArguments, "folio_descs", kPlaces},
      {kArguments, "num_pages", kNumber},
      {kArguments, "num_folios", kNumber},
  });
  std::string_view field = FieldOf(member)->getName();
  const auto *it = absl::c_find_if(kLeads, [&](const Leads &one) {
    return std::get<0>(one) == in && std::get<1>(one) == field;
  });
  return it == kLeads.end() ? "" : std::string(std::get<2>(*it));
}

Val CopyRunner::Load(State &s, const Val &address,
                     const Expr *absl_nonnull lvalue) {
  if (address.kind != Kind::kPointer || lvalue->getType()->isRecordType()) {
    return {};
  }
  if (std::optional<Val> held =
          s.Held({address.base, address.n}, WidthOf(lvalue, Context()))) {
    return held->kind == Kind::kAny ? s.New() : *held;
  }
  std::string in = s.bases.at(address.base).field;
  if (in == kState) {
    if (std::optional<Val> said = OfState(lvalue)) {
      return *said;
    }
  }
  std::string name = NameIn(in, address.n, lvalue);
  if (name == kNumber) {
    return Val::Int(way_.pages.value_or(0));
  }
  if (Has(s, absl::StrCat(kStale, name))) {
    name = absl::StrCat(kOld, name);
  }
  bool leads = !name.empty() && lvalue->getType()->isPointerType();
  return s.New({.nonzero = leads, .field = std::move(name)});
}

void CopyRunner::Store(State &s, const Val &address, Val v,
                       const Expr *absl_nonnull lvalue) {
  if (address.kind != Kind::kPointer && address.kind != Kind::kWithin) {
    s.DropShared();
    return;
  }
  std::string_view in = s.bases.at(address.base).field;
  if (IsAnyOf(in, {kRequest, kArguments, kPages, kPlaces}) ||
      (in == kState && OfState(lvalue).has_value())) {
    Refuse(absl::StrCat("it stores in what says what to copy: ",
                        NameOfLvalue(lvalue)));
    return;
  }
  bool local = s.IsLocal(address.base);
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
  if (const clang::MemberExpr *member = MemberOf(lvalue);
      member != nullptr && NameOfField(FieldOf(member)) == "pipe_buffer.len") {
    GivePipe(s, address, member);
  }
}

void CopyRunner::GivePipe(State &s, const Val &length,
                          const clang::MemberExpr *absl_nonnull lvalue) {
  const clang::FieldDecl *field = FieldOf(lvalue);
  auto of = [&](std::string_view name) {
    const clang::FieldDecl *other = FieldNamed(field->getParent(), name);
    return other == nullptr
               ? Val{}
               : s.Held(
                      {length.base, length.n - PlaceOf(field) + PlaceOf(other)},
                      WidthOf(other))
                     .value_or(Val{});
  };
  Val size = of("len");
  if (!way_.write || NameOfValue(s, of("page")) != kPage ||
      NameOfValue(s, of("offset")) != kNextAt ||
      NameOfValue(s, size) != kLeft || Has(s, kAll)) {
    Refuse("it gives the pipe what is not all that is left");
    return;
  }
  NoteCopier(s);
  Take(s, size);
}

// What the address `by` past `start`, that of a page, is; empty for none.
std::string_view InPage(std::string_view start, std::string_view by) {
  bool states = start == kStateMapped;
  if (by != (states ? kSpot : kNextAt)) {
    return "";
  }
  return states ? kSpotAt : kNext;
}

std::optional<Val> CopyRunner::Added(State &s, clang::BinaryOperatorKind op,
                                     const Val &left, const Val &right) {
  std::string_view to = NameOfValue(s, left);
  std::string_view by = NameOfValue(s, right);
  bool adds = op == clang::BO_Add;
  if (adds && IsAnyOf(to, {kMapped, kStateMapped})) {
    std::string_view at = InPage(to, by);
    return at.empty() ? std::nullopt
                      : std::optional(
                            s.New({.nonzero = true, .field = std::string(at)}));
  }
  // All that was left was taken, or some of it.
  bool all = by == kOldLeft && Has(s, kAll);
  if (!all && by != kTaken) {
    return std::nullopt;
  }
  // What it is once that is noted.
  if (!absl::ConsumePrefix(&to, kOld) ||
      adds != IsAnyOf(to, {kNext, kNextAt, kSpot})) {
    return std::nullopt;
  }
  if (all && to == kLeft) {
    return Val::Int(0);
  }
  std::string name(to);
  std::erase(s.copied, absl::StrCat(kStale, name));
  return s.New({.field = std::move(name)});
}

std::optional<Val> CopyRunner::Ordered(
    State &s, const clang::BinaryOperator *absl_nonnull e, const Val &left,
    const Val &right) {
  bool first = NameOfValue(s, left) == kLeft;
  const Val &other = first ? right : left;
  if ((!first && NameOfValue(s, right) != kLeft) ||
      other.kind != Kind::kPointer || other.n != 0 ||
      !e->getLHS()->getType()->isUnsignedIntegerType()) {
    return std::nullopt;
  }
  bool less = e->getOpcode() == clang::BO_LT || e->getOpcode() == clang::BO_LE;
  return s.New({.from = PathCell(other.base, 0),
                .field = std::string(less == first ? kIsLess : kIsMore)});
}

void CopyRunner::Learned(State &s, const Val &v, bool nonzero) {
  if ((v.kind != Kind::kPointer && v.kind != Kind::kTruth) || v.n != 0) {
    return;
  }
  bool so = nonzero != v.negated;
  const PathBase &b = s.bases.at(v.base);
  if (b.field == kLeft && !so && !Has(s, kAll)) {
    s.copied.emplace_back(kAll);
  }
  if (!b.from.has_value()) {
    return;
  }
  std::string &name = s.bases.at(b.from->first).field;
  bool is_length = name.starts_with(kLengthOf) || name == kRoom;
  if (so == (b.field == kIsMore)) {
    if (name.empty() || is_length) {
      name = absl::StrCat(kFits, name);
    }
    return;
  }
  std::string_view length = name;
  if (is_length || absl::ConsumePrefix(&length, kFits)) {
    std::string within = absl::StrCat(kWithin, length);
    if (!Has(s, within)) {
      s.copied.push_back(std::move(within));
    }
  }
}

void CopyRunner::NoteCopier(const State &s) {
  const FunctionDecl *f = running_.back();
  const PathFrame &frame = s.frames.back();
  int64_t width = SizeOf(Context().VoidPtrTy, Context()) * CHAR_BIT;
  auto held = [&](PathCell cell) {
    return s.Held(cell, width).value_or(Val{});
  };
  auto is_bytes = [&](const Val &v) {
    return IsAnyOf(NameOfValue(s, v), {kNext, kPage});
  };
  for (unsigned i = 0; i < f->getNumParams(); ++i) {
    auto local = frame.locals.find(f->getParamDecl(i));
    Val v = local == frame.locals.end() ? Val{} : held({local->second, 0});
    // The bytes themselves, or where the pointer to them is.
    if (is_bytes(v) ||
        (v.kind == Kind::kPointer && is_bytes(held({v.base, v.n})))) {
      copiers_[std::string(NameOf(f))] = i;
    }
  }
}

void CopyRunner::Take(State &s, const Val &size) {
  std::string by(NameOfValue(s, size));  // it is renamed below
  for (auto &[id, b] : s.bases) {
    if (id == size.base && by != kLeft) {
      b.field = kTaken;
    } else if (IsAnyOf(b.field, {kNext, kNextAt, kLeft})) {
      b.field = absl::StrCat(kOld, b.field);
    } else if (b.field.starts_with(kOld) || b.field.starts_with(kFits) ||
               b.field.starts_with('@') ||
               IsAnyOf(b.field, {kTaken, kIsLess, kIsMore})) {
      b.field.clear();  // of what was left before
    }
  }
  std::erase_if(s.copied, [](std::string_view event) {
    return event.starts_with(kWithin);
  });
  if (by == kLeft) {
    s.copied.emplace_back(kAll);
  }
}

void CopyRunner::Copy(State &s, const Val &to, const Val &from,
                      const Val &size) {
  if (NameOfValue(s, way_.write ? from : to) != kNext || Has(s, kAll)) {
    Refuse("it copies what is not the next that is left");
    return;
  }
  if (NameOfValue(s, way_.write ? to : from) != kSpotAt) {
    Refuse("it copies where the state does not say");
    return;
  }
  if (!IsPartOf(s, size, kRoom)) {
    Refuse("it copies a number of bytes that may be more than are left");
    return;
  }
  NoteCopier(s);
  Take(s, size);
  for (std::string_view one : {kSpot, kRoom}) {
    s.copied.push_back(absl::StrCat(kStale, one));
  }
}

CopyRunner::Outcomes CopyRunner::CopyPage(State s,
                                          const std::vector<Val> &given) {
  // The state, the page, the offset and how many.
  constexpr size_t kOffset = 2;
  constexpr size_t kSize = 3;
  int64_t pointer = SizeOf(Context().VoidPtrTy, Context());
  int64_t i = absl::c_count(s.copied, kOne);
  Outcomes out;
  if (given.size() <= kSize || given[1].kind != Kind::kPointer) {
    Refuse("what it is given is not as it was known");
    return out;
  }
  const Val &size = given[kSize];
  if (!size.IsZero()) {
    // The place of the page in the request, or a variable that has the page.
    Val page =
        s.Held({given[1].base, given[1].n}, pointer * CHAR_BIT).value_or(Val{});
    bool is_page = NameOfValue(s, page) == absl::StrCat(kPageOf, i) ||
                   (s.bases.at(given[1].base).field == kPages &&
                    given[1].n == i * pointer);
    std::string length = absl::StrCat(kLengthOf, i);
    if (!is_page || !IsPartOf(s, size, length) || Has(s, kAll) ||
        NameOfValue(s, given[kOffset]) != absl::StrCat(kOffsetOf, i)) {
      Refuse("it does not copy each page's part, in order");
      return out;
    }
  }
  out.push_back({.state = s, .returned = Val::NonZero()});
  if (!size.IsZero()) {
    s.copied.emplace_back(kOne);
    Take(s, size);
  }
  s.DropShared();
  out.push_back({.state = std::move(s), .returned = Val::Int(0)});
  return out;
}

void CopyRunner::Lose(State &s, const std::vector<Val> &given) {
  bool state = false;
  for (int base : s.Give(given)) {
    state = state || s.bases.at(base).field == kState;
    if (s.IsLocal(base)) {
      s.Lose(base);
    }
  }
  if (state) {
    // It may have another page from here on.
    for (auto &[id, b] : s.bases) {
      if (absl::StrContains(b.field, '@')) {
        b.field.clear();
      }
    }
    std::erase_if(s.copied, [](std::string_view event) {
      return absl::StrContains(event, '@');
    });
  }
  s.DropShared();
}

Val CopyRunner::CallOther(State &s, const FunctionDecl *absl_nullable callee,
                          const std::vector<Val> &given) {
  const FunctionDecl *f = callee;
  std::string_view name = f == nullptr ? "" : NameOf(f);
  if (IsMemcpy(name)) {
    Copy(s, given[0], given[1], given[2]);
    return given[0];
  }
  if (name == "__builtin_expect") {
    return given[0];
  }
  if (std::optional<int64_t> only = OnlyReturns(callee)) {
    return Val::Int(*only);
  }
  bool of_page = !given.empty() && NameOfValue(s, given[0]) == kPage;
  if (of_page && name == "kmap_local_page") {
    return s.New({.nonzero = true, .field = std::string(kMapped)});
  }
  if (!given.empty() && NameOfValue(s, given[0]) == kStatePage &&
      name == "kmap_local_page") {
    return s.New({.nonzero = true, .field = std::string(kStateMapped)});
  }
  if (of_page && name == "kmap_local_folio" &&
      NameOfValue(s, given[1]) == kNextAt) {
    return s.New({.nonzero = true, .field = std::string(kNext)});
  }
  Lose(s, given);
  return s.New();
}

bool CopyRunner::LeadsToACopy(const FuseFunction &f) const {
  absl::flat_hash_set<const FuseFunction *> seen = {&f};
  std::vector<const FuseFunction *> work = {&f};
  while (!work.empty()) {
    const FuseFunction &one = *work.back();
    work.pop_back();
    for (const clang::Stmt *stmt : one.stmts) {
      const FunctionDecl *callee = CalleeOf(stmt);
      if (const FuseFunction *ours = program_.Ours(callee)) {
        if (seen.insert(ours).second) {
          work.push_back(ours);
        }
      } else if (callee != nullptr && IsMemcpy(NameOf(callee))) {
        return true;
      }
    }
  }
  return false;
}

CopyRunner::Outcomes CopyRunner::Call(State s, const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const FunctionDecl *callee = e->getDirectCallee();
  if (const FuseFunction *ours = program_.Ours(callee)) {
    if (pages_.contains(NameOf(callee))) {
      return CopyPage(std::move(s), given);
    }
    // One of those that are followed, or a variable that may lead to one.
    if (absl::c_any_of(given, [&](const Val &v) {
          return IsFollowed(NameOfValue(s, v)) || !s.LocalsFrom(v).empty();
        })) {
      return Run(ours->decl, given, std::move(s));
    }
    if (LeadsToACopy(*ours)) {
      Refuse(absl::StrCat("it calls ", NameOf(ours->decl),
                          ", which copies something else"));
    }
  }
  Val returned = CallOther(s, callee, given);
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

std::string CopyRunner::WhyNot(const FuseFunction &f, State s,
                               const std::vector<Val> &arguments) {
  for (const Outcome &one : Run(f.decl, arguments, std::move(s))) {
    const State &end = one.state;
    if (end.Truth(one.returned) == true) {
      continue;  // it fails
    }
    if (way_.skips) {
      if (!end.copied.empty()) {
        return "it copies some where it is told to skip them";
      }
      continue;
    }
    if (absl::c_any_of(end.copied, [](std::string_view event) {
          return event.starts_with(kStale);
        })) {
      return "it does not note what it used of the state's page";
    }
    // Nothing is left, or no page.
    if (!Has(end, kAll) && absl::c_count(end.copied, kOne) != way_.pages) {
      return "it may return 0 with some left";
    }
  }
  return why_;
}

// ---- The functions ----

// One of the functions that copy a number of bytes, and how it is run.
struct Copier {
  std::vector<std::string_view> names;
  // What the parameters are, but the state, which is the first, and one more
  // that some have, `zeroing`.
  std::vector<std::string_view> parameters;
  bool counts_pages = false;
  std::string_view says;
};

// The ways that `f` is run.
std::vector<Way> WaysOf(const Copier &c) {
  std::vector<Way> ways = {
      {.write = true}, {.write = false}, {.write = false, .zeroing = true}};
  if (!c.counts_pages) {
    return ways;
  }
  std::vector<Way> all;
  for (int pages = 0; pages <= kMostPages; ++pages) {
    for (Way way : ways) {
      way.pages = pages;
      all.push_back(way);
    }
  }
  return all;
}

// Whether the parameters of `f` are as `c` has them.
bool IsAsKnown(const Copier &c, const FunctionDecl *absl_nonnull f) {
  size_t known = c.parameters.size() + 1;
  if (f->getNumParams() != known && f->getNumParams() != known + 1) {
    return false;
  }
  for (size_t i = 0; i < c.parameters.size(); ++i) {
    clang::QualType type =
        f->getParamDecl(static_cast<unsigned>(i + 1))->getType();
    bool is_pointer = IsAnyOf(c.parameters[i], {kNext, kHolder});
    if (is_pointer ? !type->isPointerType() : !type->isUnsignedIntegerType()) {
      return false;
    }
  }
  return true;
}

class Finder {
 public:
  Finder(std::string_view kernel, const FuseProgram &program)
      : kernel_(kernel), program_(program) {}

  // Adds the row of `c`, where the kernel has one.
  void Add(const Copier &c);
  WholeCopies Found() && { return std::move(found_); }

 private:
  // Why `f` may not do so; what it has copy goes in `copiers`.
  std::string WhyNot(const Copier &c, const FuseFunction &f, Way way,
                     ReadFunctions &copiers) const;

  // The row of `f`, which is one of `c`.
  std::string RowOf(const Copier &c, const FuseFunction &f);

  std::string kernel_;
  const FuseProgram &program_;
  absl::btree_set<std::string> pages_;  // the functions that copy a page's part
  WholeCopies found_;
};

std::string Finder::WhyNot(const Copier &c, const FuseFunction &f, Way way,
                           ReadFunctions &copiers) const {
  CopyRunner runner(program_, way,
                    c.counts_pages ? pages_ : absl::btree_set<std::string>());
  State s;
  std::vector<Val> arguments = {
      s.New({.nonzero = true, .field = std::string(kState)})};
  for (std::string_view name : c.parameters) {
    arguments.push_back(
        s.New({.nonzero = name == kHolder, .field = std::string(name)}));
  }
  if (arguments.size() < f.decl->getNumParams()) {
    arguments.push_back(Val::Int(way.zeroing ? 1 : 0));
  }
  std::string why = runner.WhyNot(f, std::move(s), arguments);
  if (why.empty() && !way.skips && !c.counts_pages) {
    if (runner.copiers().empty()) {
      return "it copies nothing";
    }
    for (const auto &[name, bytes] : runner.copiers()) {
      copiers[name] = {.does = ReadFunction::Does::kCopier, .bytes = bytes};
    }
  }
  return why;
}

std::string Finder::RowOf(const Copier &c, const FuseFunction &f) {
  constexpr std::string_view kNot =
      " not derived: whether it copies all it is told to: ";
  if (!IsAsKnown(c, f.decl)) {
    return absl::StrCat(kernel_, " ", f.where, kNot,
                        "its parameters are not as they were known");
  }
  bool copies_page = c.parameters[0] == kHolder;
  std::vector<Way> ways = WaysOf(c);
  bool may_skip =
      copies_page && FieldNamed(RecordOf(f.decl->getParamDecl(0)->getType()),
                                "skip_folio_copy") != nullptr;
  if (may_skip) {
    ways.push_back({.write = true, .skips = true});
  }
  ReadFunctions copiers;
  for (const Way &way : ways) {
    if (std::string why = WhyNot(c, f, way, copiers); !why.empty()) {
      return absl::StrCat(kernel_, " ", f.where, kNot, why);
    }
  }
  std::string name(NameOf(f.decl));
  if (copies_page) {
    pages_.insert(name);
    copiers[name] = {.does = ReadFunction::Does::kCopier, .bytes = 1};
  } else {
    copiers[name] = {.does = ReadFunction::Does::kInside};
  }
  found_.functions.insert(copiers.begin(), copiers.end());
  return absl::StrCat(kernel_, " whole ", f.where, " | ", c.says, ", or fails",
                      may_skip ? "; skip_folio_copy: none" : "");
}

void Finder::Add(const Copier &c) {
  for (const auto &f : program_.functions()) {
    if (absl::c_linear_search(c.names, NameOf(f->decl))) {
      found_.rows.push_back(RowOf(c, *f));
    }
  }
}

}  // namespace

WholeCopies FollowWholeCopies(std::string_view kernel,
                              std::span<clang::ASTContext *const> units,
                              std::string_view root) {
  FuseProgram program(units, root);
  Finder finder(kernel, program);
  finder.Add({.names = {"fuse_copy_one"},
              .parameters = {kNext, kLeft},
              .says = "all of its bytes, in order"});
  finder.Add({.names = {"fuse_copy_page", "fuse_copy_folio"},
              .parameters = {kHolder, kNextAt, kLeft},
              .says = "all of its bytes from its offset, in order, or the pipe "
                      "is given them"});
  finder.Add({.names = {"fuse_copy_pages", "fuse_copy_folios"},
              .parameters = {kLeft},
              .counts_pages = true,
              .says = "of each page, in order, from its offset, its length or "
                      "what is left, until no byte or page is"});
  return std::move(finder).Found();
}

}  // namespace dcfs

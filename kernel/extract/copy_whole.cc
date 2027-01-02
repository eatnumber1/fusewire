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
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/bit_ops.h"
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

// As in references.h: one that no kernel comes near.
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
// Where in the page what is left ends:
constexpr std::string_view kEndAt = "end at";
constexpr std::string_view kMapped = "mapped";
// What is some of those bytes, or of the state's page, but no more what is said
// above:
constexpr std::string_view kUsed = "used";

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
// The buffer of the pipe that the state fills next, how many it has filled, and
// the one that its page is of.
constexpr std::string_view kBuffer = "/buffer";
constexpr std::string_view kFilled = "/filled";
constexpr std::string_view kCurrent = "/current";
constexpr std::string_view kOneMore = "/one more";  // than kFilled
// A number below 0, unless it is 0.
constexpr std::string_view kError = "/error";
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
// Some was copied; the pipe was given some; and the state goes on to the next
// buffer, or counts it.
constexpr std::string_view kSome = "some";
constexpr std::string_view kPiped = "piped";
constexpr std::string_view kToNext = "to next";
constexpr std::string_view kCounted = "counted";

// The functions that are not run, whose text a person read
// (user_memory_read.txt). They leave the request that the state has, and return
// an error or 0; or 1, for a page that was not moved, and none is here.
constexpr auto kRead = std::to_array<std::string_view>(
    {"fuse_copy_fill", "fuse_try_move_folio", "fuse_try_move_page"});

// The functions of the rest of the kernel that the copies may call: any other
// is refused. These may be given a page, or where its bytes are, and leave
// those as they are.
constexpr auto kLeaveBytes = std::to_array<std::string_view>(
    {"__kunmap_local", "_compound_head", "flush_dcache_folio",
     "flush_dcache_page", "folio_get", "folio_get_checked", "folio_put",
     "folio_size", "get_page", "kmap_local_folio", "kmap_local_page",
     "put_page", "set_page_dirty_lock"});

// These, and those of a bit (bit_ops.h), change no more than they are given,
// which must be of the request.
constexpr auto kOfRequest =
    std::to_array<std::string_view>({"spin_lock", "spin_unlock"});
// These clear the page that they are given.
constexpr auto kClear =
    std::to_array<std::string_view>({"clear_highpage", "folio_zero_range"});
// This clears two parts of it, each from one place to another.
constexpr std::string_view kClearParts = "folio_zero_segments";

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

// Whether memory called `name` has bytes that are copied, or of the state's
// page.
bool IsOfBytes(std::string_view name) {
  absl::ConsumePrefix(&name, kOld);
  return name.starts_with(kPageOf) ||
         IsAnyOf(name, {kNext, kPage, kMapped, kUsed, kStatePage, kStateMapped,
                        kSpotAt});
}

// What `b` was called is of before.
void Forget(PathBase &b) {
  b.field = IsOfBytes(b.field) ? std::string(kUsed) : "";
}

// Whether `v`, which is not 0, is an error.
bool IsAnError(const State &s, const Val &v) {
  return v.kind == Kind::kError || (v.kind == Kind::kInt && v.n < 0) ||
         NameOfValue(s, v) == kError;
}

// The field of the memory that the pointer in `lvalue` leads to that `lvalue`
// is, or is in; null when it is none.
const clang::FieldDecl *absl_nullable OutermostField(
    const Expr *absl_nonnull lvalue) {
  const clang::MemberExpr *member = MemberOf(lvalue);
  while (member != nullptr && !member->isArrow()) {
    member = MemberOf(member->getBase()->IgnoreParens());
  }
  return member == nullptr ? nullptr : FieldOf(member);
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
  void Assembly(State & /*s*/, const std::vector<Val> & /*given*/) override {
    Refuse("it has assembly, which is not followed");
  }
  void Cleanup(State & /*s*/, const clang::VarDecl & /*var*/) override {
    Refuse("it has a cleanup, which is not followed");
  }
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
  std::string WhyNoStore(const State &s, const Val &address,
                         const Expr *absl_nonnull lvalue) const;
  void StoreInState(State &s, int64_t n, const Val &v,
                    const Expr *absl_nonnull lvalue);
  static void HasAnotherPage(State &s);
  bool MayClear(const State &s, const Val &v) const;
  // Whether kClearParts, which is given `given`, clears no byte that it was
  // told to copy, where those are there already.
  bool ClearsAround(const State &s, const std::vector<Val> &given) const;
  std::string WhyNoCall(const State &s, std::string_view name,
                        const std::vector<Val> &given) const;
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
  static std::optional<Val> Mapped(State &s, std::string_view name,
                                   const std::vector<Val> &given);
  // A function that is not run.
  Val CallOther(State &s, const FunctionDecl *absl_nullable callee,
                const std::vector<Val> &given);
  std::string WhyNotSo(const Outcome &one) const;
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
      {kState, "pipebufs", kBuffer},
      {kState, "nr_segs", kFilled},
      {kState, "currbuf", kCurrent},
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
  // It may have no buffer.
  bool leads = !name.empty() && lvalue->getType()->isPointerType() &&
               !IsAnyOf(name, {kBuffer, kCurrent});
  return s.New({.nonzero = leads, .field = std::move(name)});
}

// What of the state's page is noted when `name`, or 0, is stored in the state's
// `field`; empty for nothing.
std::string_view NotedBy(std::string_view field, std::string_view name,
                         bool zero) {
  if (field == "offset" && name == kSpot) {
    return kSpot;
  }
  return field == "len" && (zero || name == kRoom) ? kRoom : "";
}

// What counts the pipe's buffer, when `name`, or the buffer after it, is stored
// in the state's `field`; empty for nothing.
std::string_view CountedBy(std::string_view field, std::string_view name,
                           bool is_next) {
  if (field == "pipebufs" && is_next) {
    return kToNext;
  }
  return field == "nr_segs" && name == kOneMore ? kCounted : "";
}

// `v` is to be stored in the state's `lvalue`, which is `n` bytes into it.
void CopyRunner::StoreInState(State &s, int64_t n, const Val &v,
                              const Expr *absl_nonnull lvalue) {
  const clang::FieldDecl *in = OutermostField(lvalue);
  std::string_view field = in == nullptr || StartOf(lvalue, n) != 0
                               ? ""
                               : std::string_view(in->getName());
  bool is_next = v.kind == Kind::kPointer &&
                 s.bases.at(v.base).field == kBuffer &&
                 lvalue->getType()->isPointerType() &&
                 v.n == SizeOf(lvalue->getType()->getPointeeType(), Context());
  if (field == "ring") {
    return;  // it counts what was copied for others
  }
  if (IsAnyOf(field, {"pg", "currbuf"}) && v.IsZero()) {
    // It has no page, until it is given one, and must say so.
    HasAnotherPage(s);
    s.copied.push_back(absl::StrCat(kStale, kRoom));
    return;
  }
  std::string_view name = NameOfValue(s, v);
  if (std::string_view noted = NotedBy(field, name, v.IsZero());
      !noted.empty()) {
    std::erase(s.copied, absl::StrCat(kStale, noted));
    return;
  }
  std::string_view counted = CountedBy(field, name, is_next);
  if (counted.empty() || Has(s, counted)) {
    Refuse(absl::StrCat("it stores in the state's ", field,
                        " what does not follow from what was copied"));
    return;
  }
  s.copied.emplace_back(counted);
}

// Why a store in `lvalue`, which is at `address`, is refused; empty where it
// is not.
std::string CopyRunner::WhyNoStore(const State &s, const Val &address,
                                   const Expr *absl_nonnull lvalue) const {
  if (address.kind == Kind::kStatic) {
    return "it stores where others find it what may lead to the bytes";
  }
  if (address.kind != Kind::kPointer && address.kind != Kind::kWithin) {
    return "it stores where that is not known";
  }
  std::string_view in = s.bases.at(address.base).field;
  if (IsAnyOf(in, {kRequest, kArguments, kPages, kPlaces}) ||
      (in == kState && OfState(lvalue).has_value())) {
    return absl::StrCat("it stores in what says what to copy: ",
                        NameOfLvalue(lvalue));
  }
  bool known =
      s.IsLocal(address.base) || (address.kind == Kind::kPointer &&
                                  IsAnyOf(in, {kState, kBuffer, kCurrent}));
  if (!known) {
    return absl::StrCat("it stores in what may be the bytes: ",
                        NameOfLvalue(lvalue));
  }
  return in == kBuffer && Has(s, kPiped)
             ? "it changes the buffer that the pipe was given"
             : "";
}

void CopyRunner::Store(State &s, const Val &address, Val v,
                       const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kStatic && v.kind == Kind::kInt) {
    s.DropShared();
    return;
  }
  if (std::string why = WhyNoStore(s, address, lvalue); !why.empty()) {
    Refuse(why);
    return;
  }
  std::string_view in = s.bases.at(address.base).field;
  bool local = s.IsLocal(address.base);
  if (in == kState) {
    StoreInState(s, address.n, v, lvalue);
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
  if (const clang::MemberExpr *member = MemberOf(lvalue);
      in == kBuffer && member != nullptr &&
      NameOfField(FieldOf(member)) == "pipe_buffer.len") {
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
               : s.Held({length.base, PlaceOf(other)}, WidthOf(other))
                     .value_or(Val{});
  };
  Val size = of("len");
  if (!way_.write || StartOf(lvalue, length.n) != 0 ||
      NameOfValue(s, of("page")) != kPage ||
      NameOfValue(s, of("offset")) != kNextAt ||
      NameOfValue(s, size) != kLeft || Has(s, kAll)) {
    Refuse("it gives the pipe what is not all that is left");
    return;
  }
  NoteCopier(s);
  Take(s, size);
  s.copied.emplace_back(kPiped);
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
  if (adds && to == kFilled && right.kind == Kind::kInt && right.n == 1) {
    return s.New({.field = std::string(kOneMore)});
  }
  if (adds && to == kNextAt && by == kLeft) {
    return s.New({.field = std::string(kEndAt)});
  }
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
  return s.New({.field = std::string(to)});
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
    } else if (IsAnyOf(b.field, {kNext, kNextAt, kLeft, kSpot, kRoom})) {
      b.field = absl::StrCat(kOld, b.field);
    } else if (b.field.starts_with(kOld) || b.field.starts_with(kFits) ||
               b.field.starts_with('@') ||
               IsAnyOf(b.field, {kTaken, kIsLess, kIsMore})) {
      Forget(b);  // it is of what was left before
    }
  }
  std::erase_if(s.copied, [](std::string_view event) {
    return event.starts_with(kWithin);
  });
  if (by == kLeft) {
    s.copied.emplace_back(kAll);
  }
  if (!Has(s, kSome)) {
    s.copied.emplace_back(kSome);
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
    std::string stale = absl::StrCat(kStale, one);
    if (!Has(s, stale)) {
      s.copied.push_back(std::move(stale));
    }
  }
}

CopyRunner::Outcomes CopyRunner::CopyPage(State s,
                                          const std::vector<Val> &given) {
  // The third parameter of fuse_copy_folio (dev.c), after state and page.
  constexpr size_t kOffset = 2;
  // Its fourth.
  constexpr size_t kSize = 3;
  int64_t pointer = SizeOf(Context().VoidPtrTy, Context());
  int64_t i = absl::c_count(s.copied, kOne);
  Outcomes out;
  if (given.size() <= kSize || given[1].kind != Kind::kPointer) {
    Refuse("what it is given is not as it was known");
    return out;
  }
  if (NameOfValue(s, given[0]) != kState) {
    Refuse("it copies to another state than its own");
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
  out.push_back({.state = s, .returned = {}});
  out.back().returned =
      out.back().state.New({.nonzero = true, .field = std::string(kError)});
  if (!size.IsZero()) {
    s.copied.emplace_back(kOne);
    Take(s, size);
  }
  s.DropShared();
  out.push_back({.state = std::move(s), .returned = Val::Int(0)});
  return out;
}

// The state may have another page from here on.
void CopyRunner::HasAnotherPage(State &s) {
  for (auto &[id, b] : s.bases) {
    if (absl::StrContains(b.field, '@')) {
      Forget(b);
    }
  }
  std::erase_if(s.copied, [](std::string_view event) {
    return absl::StrContains(event, '@');
  });
}

void CopyRunner::Lose(State &s, const std::vector<Val> &given) {
  bool state = false;
  for (int base : s.Give(given)) {
    state = state || s.bases.at(base).field == kState;
  }
  if (state) {
    HasAnotherPage(s);
  }
  s.DropShared();
}

// Whether `v` is a page whose bytes are yet to be copied over.
bool CopyRunner::MayClear(const State &s, const Val &v) const {
  if (way_.write || way_.skips || v.kind != Kind::kPointer) {
    return false;
  }
  std::string_view name = s.bases.at(v.base).field;
  int page = 0;
  if (absl::ConsumePrefix(&name, kPageOf) && absl::SimpleAtoi(name, &page)) {
    return page >= absl::c_count(s.copied, kOne);
  }
  return name == kPage && !Has(s, kSome);
}

bool CopyRunner::ClearsAround(const State &s,
                              const std::vector<Val> &given) const {
  // folio_zero_segments(folio, start1, xend1, start2, xend2)
  constexpr size_t kSecondStart = 3;
  return !way_.write && way_.skips && NameOfValue(s, given[0]) == kPage &&
         given[1].IsZero() && NameOfValue(s, given[2]) == kNextAt &&
         NameOfValue(s, given[kSecondStart]) == kEndAt;
}

// Where the function `name` maps the page that it is given.
std::optional<Val> CopyRunner::Mapped(State &s, std::string_view name,
                                      const std::vector<Val> &given) {
  std::string_view page = given.empty() ? "" : NameOfValue(s, given[0]);
  std::string_view at;
  if (name == "kmap_local_page" && page == kPage) {
    at = kMapped;
  } else if (name == "kmap_local_page" && page == kStatePage) {
    at = kStateMapped;
  } else if (name == "kmap_local_folio" && page == kPage &&
             NameOfValue(s, given[1]) == kNextAt) {
    at = kNext;
  }
  return at.empty() ? std::nullopt
                    : std::optional(
                          s.New({.nonzero = true, .field = std::string(at)}));
}

// Why a call of `name`, which is not run, is refused; empty where it is not.
std::string CopyRunner::WhyNoCall(const State &s, std::string_view name,
                                  const std::vector<Val> &given) const {
  auto all = [&](auto &&may) { return absl::c_all_of(given, may); };
  auto is_number = [](const Val &v) { return v.kind == Kind::kInt; };
  auto is_in = [&](const Val &v, std::initializer_list<std::string_view> in) {
    return (v.kind == Kind::kPointer || v.kind == Kind::kWithin) &&
           IsAnyOf(s.bases.at(v.base).field, in);
  };
  bool may = all(is_number) || name == "__builtin_constant_p" ||
             absl::c_linear_search(kRead, name);
  if (absl::c_linear_search(kLeaveBytes, name)) {
    may = !absl::c_any_of(given, [&](const Val &v) {
      return is_in(v, {kState, kBuffer, kCurrent});
    });
  } else if (absl::c_linear_search(kOfRequest, name) ||
             BitOpOf(name).has_value()) {
    may =
        all([&](const Val &v) { return is_number(v) || is_in(v, {kRequest}); });
  } else if (absl::c_linear_search(kClear, name)) {
    may = !given.empty() && MayClear(s, given[0]);
  } else if (name == kClearParts) {
    may = ClearsAround(s, given);
  }
  return may ? ""
             : absl::StrCat("it calls ",
                            name.empty() ? "what is not known" : name,
                            ", which may change what it is given");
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
  if (std::optional<Val> mapped = Mapped(s, name, given)) {
    return *mapped;
  }
  if (std::string why = WhyNoCall(s, name, given); !why.empty()) {
    Refuse(why);
    return {};
  }
  Lose(s, given);
  return s.New(
      {.field = std::string(absl::c_linear_search(kRead, name) ? kError : "")});
}

CopyRunner::Outcomes CopyRunner::Call(State s, const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const FunctionDecl *callee = e->getDirectCallee();
  const FuseFunction *ours = program_.Ours(callee);
  if (ours != nullptr && pages_.contains(NameOf(ours->decl))) {
    return CopyPage(std::move(s), given);
  }
  if (ours != nullptr && !absl::c_linear_search(kRead, NameOf(ours->decl))) {
    return Run(ours->decl, given, std::move(s));
  }
  Val returned = CallOther(s, callee, given);
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

// Why a path must not end so; empty for none.
std::string CopyRunner::WhyNotSo(const Outcome &one) const {
  const State &end = one.state;
  if (end.Truth(one.returned) == true) {
    if (!IsAnError(end, one.returned)) {
      return "it may return what is no error, and not 0";
    }
    return "";
  }
  if (way_.skips) {
    if (!end.copied.empty()) {
      return "it copies some where it is told to skip them";
    }
    return "";
  }
  if (absl::c_any_of(end.copied, [](std::string_view event) {
        return event.starts_with(kStale);
      })) {
    return "it does not note what it used of the state's page";
  }
  if (Has(end, kPiped) != Has(end, kToNext) ||
      Has(end, kPiped) != Has(end, kCounted)) {
    return "it does not count the buffer that it filled";
  }
  // Nothing is left, or no page.
  if (!Has(end, kAll) && absl::c_count(end.copied, kOne) != way_.pages) {
    return "it may return 0 with some left";
  }
  return "";
}

std::string CopyRunner::WhyNot(const FuseFunction &f, State s,
                               const std::vector<Val> &arguments) {
  for (const Outcome &one : Run(f.decl, arguments, std::move(s))) {
    if (std::string why = WhyNotSo(one); !why.empty()) {
      return why;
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

constexpr std::string_view kNot =
    " not derived: whether it copies all it is told to: ";

std::string Finder::RowOf(const Copier &c, const FuseFunction &f) {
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
    ways.push_back({.write = false, .skips = true});
    ways.push_back({.write = false, .skips = true, .zeroing = true});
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
  bool any = false;
  for (const auto &f : program_.functions()) {
    if (absl::c_linear_search(c.names, NameOf(f->decl))) {
      found_.rows.push_back(RowOf(c, *f));
      any = true;
    }
  }
  // A kernel that copies has each.
  if (!any && absl::c_any_of(program_.functions(), [](const auto &f) {
        return absl::c_any_of(f->decl->parameters(),
                              [](const clang::ParmVarDecl *absl_nonnull one) {
                                return IsRecord(one->getType(),
                                                "fuse_copy_state");
                              });
      })) {
    found_.rows.push_back(absl::StrCat(kernel_, " fs/fuse/dev.c", kNot,
                                       "no function is ",
                                       absl::StrJoin(c.names, " or ")));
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

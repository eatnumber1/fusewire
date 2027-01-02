// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/ring.h"

#include <climits>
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
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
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
// What the two parameters are called in the names of what they lead to.
constexpr std::string_view kRequest = "req";
constexpr std::string_view kEntry = "ent";
constexpr std::string_view kPayload = "payload";
constexpr std::string_view kHeader = "in.h";
constexpr std::string_view kPages = "pages";
constexpr std::string_view kBuffer = "buffer";

// The name of the `bits` bits that are loaded `at` bytes into what `name`
// names.
std::string Loaded(std::string_view name, int64_t at, int64_t bits) {
  return absl::StrCat(name, "[", at, ":", bits, "]");
}
std::string Loaded(std::string_view name, const FieldDecl *absl_nonnull field) {
  return Loaded(name, OffsetOf(field), WidthOf(field));
}

std::string Argument(int i) { return absl::StrCat("in_args[", i, "]"); }

// Where in the structs of one kernel what a request has is.
struct Layout {
  std::string args;     // the name of the request's `args`
  std::string headers;  // that of the entry's
  std::string payload;  // that of the pointer to the entry's payload
  int64_t header = 0;   // in the request
  int64_t header_size = 0;
  int64_t in_args = 0;   // in `args`
  int64_t argument = 0;  // the size of one of in_args
  int64_t size = 0;      // in one of them
  int64_t value = 0;
  int64_t size_width = 0;  // in bits
  int64_t value_width = 0;
  std::string unique;      // the name of the header's, in the request
  bool zero_copy = false;  // whether a request can have it
  int count = 0;           // how many in_args has
  const clang::RecordDecl *absl_nullable ring = nullptr;  // what `headers` is
};

// What a load of the pointer to the entry's payload is called: `payload`, or
// the start of it where that is an iovec.
std::string NameOfPayload(const FieldDecl *absl_nonnull payload) {
  const FieldDecl *start = FieldNamed(RecordOf(payload->getType()), "iov_base");
  return payload->getType()->isRecordType() && start != nullptr
             ? Loaded(kEntry, OffsetOf(payload) + OffsetOf(start),
                      WidthOf(start))
             : Loaded(kEntry, payload);
}

// Nothing where a struct is not as it was known.
std::optional<Layout> LayoutOf(const clang::RecordDecl *absl_nullable request,
                               const clang::RecordDecl *absl_nullable entry) {
  const FieldDecl *in = FieldNamed(request, "in");
  const FieldDecl *args = FieldNamed(request, "args");
  const FieldDecl *headers = FieldNamed(entry, "headers");
  const FieldDecl *payload = FieldNamed(entry, "payload");
  if (in == nullptr || args == nullptr || headers == nullptr ||
      payload == nullptr) {
    return std::nullopt;
  }
  const FieldDecl *header = FieldNamed(RecordOf(in->getType()), "h");
  const FieldDecl *in_args = FieldNamed(RecordOf(args->getType()), "in_args");
  const clang::ASTContext &context = request->getASTContext();
  const clang::ConstantArrayType *array =
      in_args == nullptr ? nullptr
                         : context.getAsConstantArrayType(in_args->getType());
  const FieldDecl *unique =
      header == nullptr ? nullptr
                        : FieldNamed(RecordOf(header->getType()), "unique");
  if (unique == nullptr || array == nullptr) {
    return std::nullopt;
  }
  const clang::RecordDecl *argument = RecordOf(array->getElementType());
  const FieldDecl *size = FieldNamed(argument, "size");
  const FieldDecl *value = FieldNamed(argument, "value");
  if (size == nullptr || value == nullptr) {
    return std::nullopt;
  }
  return Layout{
      .args = Loaded(kRequest, args),
      .headers = Loaded(kEntry, headers),
      .payload = NameOfPayload(payload),
      .header = OffsetOf(in) + OffsetOf(header),
      .header_size = SizeOf(header->getType(), context),
      .in_args = OffsetOf(in_args),
      .argument = SizeOf(array->getElementType(), context),
      .size = OffsetOf(size),
      .value = OffsetOf(value),
      .size_width = WidthOf(size),
      .value_width = WidthOf(value),
      .unique =
          Loaded(kRequest, OffsetOf(in) + OffsetOf(header) + OffsetOf(unique),
                 WidthOf(unique)),
      .zero_copy =
          FieldNamed(RecordOf(args->getType()), "zero_copy") != nullptr,
      .count = static_cast<int>(array->getSize().getZExtValue()),
      .ring = RecordOf(headers->getType())};
}

// A request, as far as what is copied turns on it.
struct Shape {
  int arguments = 0;
  bool pages = false;      // in_pages
  bool no_first = false;   // the first argument has no size
  bool zero_copy = false;  // zero_copy, and that of the queue
};

class RingRunner : private PathRunner {
 public:
  RingRunner(const FuseProgram &program, Layout layout, Shape shape)
      : PathRunner(kMaxSteps, /*counts=*/true),
        program_(program),
        layout_(std::move(layout)),
        shape_(shape) {}

  // What each path through `f` that does not fail copies, `TO=WHAT`.
  absl::btree_set<std::vector<std::string>> Copied(const FuseFunction &f);
  // Why it is not known; empty when it is.
  const std::string &why() const { return why_; }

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
    CallOther(s, "assembly", given);
  }
  void Cleanup(State &s, const clang::VarDecl & /*var*/) override {
    CallOther(s, "", {});
  }

  // Some other function, or assembly, `name`, that is given `given`, runs.
  Val CallOther(State &s, std::string_view name, const std::vector<Val> &given);
  // Whether the memory `name` has some of what was copied, or will.
  bool IsOfRing(const State &s, std::string_view name) const;

  // What `size` bytes at `from` are; empty when that is not known.
  std::string WhatIs(const State &s, const Val &from, const Val &size) const;
  std::string ArgumentAt(const std::string &from,
                         const std::string &size) const;
  // What the entry's own part of the headers, of which `size` bytes `at` are
  // copied, says; empty when that is not all of it.
  std::string OfEntry(const State &s, int at, const Val &size,
                      const clang::RecordDecl *absl_nonnull record) const;
  // fuse_copy_one, or where `pages` fuse_copy_folios.
  Outcomes CopyToPayload(State s, bool pages, const CallExpr *absl_nonnull e,
                         const std::vector<Val> &given);
  // What `field` is by the shape; nothing for one that it does not say.
  std::optional<Val> OfShape(std::string_view field) const;
  // The kernel's functions that copy a request, and memset; nothing for others.
  std::optional<Outcomes> Known(State &s, std::string_view name,
                                const CallExpr *absl_nonnull e,
                                const std::vector<Val> &given);
  // Where in the ring's headers `to` is; empty when it is not.
  std::string WhereIs(const State &s, const Val &to) const;
  // Copies `what` to `to`, or returns `error`.
  Outcomes Copy(State s, const std::string &to, const std::string &what,
                const Val &error);

  const FuseProgram &program_;
  Layout layout_;
  Shape shape_;
  std::string why_;
};

// The name of the memory that `v` is somewhere in; empty for none.
std::string NameOfMemory(const State &s, const Val &v) {
  return v.kind == Kind::kPointer || v.kind == Kind::kWithin
             ? s.bases.at(v.base).field
             : "";
}

// The name of what `v` is, and not of a number more; empty for none.
std::string NameOfValue(const State &s, const Val &v) {
  return v.kind == Kind::kPointer && v.n == 0 ? s.bases.at(v.base).field : "";
}

// What `field` of the variable or memory `base` has.
Val FieldOfBase(const State &s, int base, const FieldDecl *absl_nonnull field) {
  return s.Held({base, PlaceOf(field)}, WidthOf(field)).value_or(Val{});
}

bool IsOfRequest(std::string_view name, const Layout &layout) {
  return name == kRequest || name == layout.args;
}

bool RingRunner::IsOfRing(const State &s, std::string_view name) const {
  return name == layout_.headers ||
         (name == layout_.payload &&
          absl::c_any_of(s.copied, [](std::string_view part) {
            return part.starts_with(kPayload);
          }));
}

Val RingRunner::CallOther(State &s, std::string_view name,
                          const std::vector<Val> &given) {
  for (int base : s.Give(given)) {
    const std::string &had = s.bases.at(base).field;
    if (IsOfRequest(had, layout_)) {
      Refuse(absl::StrCat("it gives a request to ", name,
                          ", whose source is not here"));
    } else if (IsOfRing(s, had)) {
      Refuse(absl::StrCat("it gives the ring's memory to ", name));
    }
    s.Lose(base);
  }
  s.DropShared();
  return s.New();
}

std::optional<Val> RingRunner::OfShape(std::string_view field) const {
  if (field == "fuse_args.in_numargs") {
    return Val::Int(shape_.arguments);
  }
  if (field == "fuse_args.in_pages") {
    return Val::Int(shape_.pages ? 1 : 0);
  }
  if (field == "fuse_args.zero_copy" || field == "fuse_ring_queue.zero_copy") {
    return Val::Int(shape_.zero_copy ? 1 : 0);
  }
  return std::nullopt;
}

Val RingRunner::Load(State &s, const Val &address,
                     const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kPointer) {
    if (std::optional<Val> known =
            s.Held({address.base, address.n}, WidthOf(lvalue, Context()))) {
      return *known;
    }
  }
  std::string field = NameOfLvalue(lvalue);
  if (std::optional<Val> said = OfShape(field)) {
    return *said;
  }
  if (address.kind == Kind::kStatic) {
    return LoadStatic(address);
  }
  if (address.kind != Kind::kPointer) {
    return {};
  }
  if (field == "fuse_ring_ent.zero_copied") {
    return Val::Int(0);  // ring.h
  }
  const PathBase &in = s.bases.at(address.base);
  if (in.field.empty() || in.field.starts_with('=')) {
    return {};
  }
  if (lvalue->getType()->isRecordType()) {
    return s.New({.field = absl::StrCat("=", in.field, "+", address.n)});
  }
  bool first =
      in.field == layout_.args && address.n == layout_.in_args + layout_.size;
  if (first && shape_.no_first) {
    return Val::Int(0);
  }
  int64_t width = WidthOf(lvalue, Context());
  return s.New({.nonzero = first && width == layout_.size_width,
                .field = Loaded(in.field, address.n, width)});
}

void RingRunner::Store(State &s, const Val &address, Val v,
                       const Expr *absl_nonnull lvalue) {
  std::string name = NameOfLvalue(lvalue);
  std::string_view owner = std::string_view(name).substr(0, name.find('.'));
  bool local =
      (address.kind == Kind::kPointer || address.kind == Kind::kWithin) &&
      s.IsLocal(address.base);
  if (!local && (IsOfRequest(NameOfMemory(s, address), layout_) ||
                 owner == "fuse_req" || owner == "fuse_args" ||
                 owner == "fuse_in_arg" || owner == "fuse_in_header")) {
    Refuse(absl::StrCat("it stores in a request: ", name));
  }
  if (IsOfRing(s, NameOfMemory(s, address))) {
    Refuse(absl::StrCat("it stores in the ring's memory: ", name));
  }
  if (address.kind != Kind::kPointer && address.kind != Kind::kWithin) {
    s.DropShared();
    return;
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

std::string RingRunner::ArgumentAt(const std::string &from,
                                   const std::string &size) const {
  for (int i = 0; i < shape_.arguments; ++i) {
    int64_t at = layout_.in_args + (i * layout_.argument);
    if (from == Loaded(layout_.args, at + layout_.value, layout_.value_width) &&
        size == Loaded(layout_.args, at + layout_.size, layout_.size_width)) {
      return Argument(i);
    }
  }
  return "";
}

std::string RingRunner::OfEntry(
    const State &s, int at, const Val &size,
    const clang::RecordDecl *absl_nonnull record) const {
  const FieldDecl *id = FieldNamed(record, "commit_id");
  const FieldDecl *flags = FieldNamed(record, "flags");
  if (id == nullptr || flags == nullptr || size.kind != Kind::kInt ||
      size.n != SizeOf(s.bases.at(at).var->getType(), Context())) {
    return "";
  }
  Val said = FieldOfBase(s, at, flags);
  std::string name = NameOfValue(s, FieldOfBase(s, at, id));
  return name == layout_.unique && said.kind == Kind::kInt
             ? absl::StrCat("commit_id:in.h.unique,flags:", said.n)
             : "";
}

// Whether the copy state at `to` leaves the pages out.
constexpr std::string_view kSkips = "skip_folio_copy";
// Whether it copies from a request, or else to one.
constexpr std::string_view kWrites = "write";

// Whether the copy state at `to` has `name` set; nothing when that is not
// known. Where it has no such field, `without`.
std::optional<bool> FlagOf(const State &s, const Val &to, std::string_view name,
                           std::optional<bool> without) {
  if (to.kind != Kind::kPointer || to.n != 0 || !s.IsLocal(to.base)) {
    return std::nullopt;
  }
  const FieldDecl *flag =
      FieldNamed(RecordOf(s.bases.at(to.base).var->getType()), name);
  return flag == nullptr ? without : s.Truth(FieldOfBase(s, to.base, flag));
}

std::string RingRunner::WhatIs(const State &s, const Val &from,
                               const Val &size) const {
  if (from.kind != Kind::kPointer) {
    return "";
  }
  const PathBase &in = s.bases.at(from.base);
  std::string name = in.field;
  std::string at = absl::StrCat(name, "+", from.n);
  if (in.var != nullptr) {
    std::optional<Val> held;
    if (size.kind == Kind::kInt) {
      held = s.Held({from.base, from.n}, size.n * CHAR_BIT);
    }
    std::string copied = NameOfValue(s, held.value_or(Val{}));
    if (!copied.starts_with('=')) {
      const clang::RecordDecl *record = RecordOf(in.var->getType());
      return record == nullptr || from.n != 0
                 ? ""
                 : OfEntry(s, from.base, size, record);
    }
    at = copied.substr(1);
  }
  if (at == absl::StrCat(kRequest, "+", layout_.header)) {
    return size.kind == Kind::kInt && size.n == layout_.header_size
               ? std::string(kHeader)
               : "";
  }
  return from.n == 0 ? ArgumentAt(name, NameOfValue(s, size)) : "";
}

std::string RingRunner::WhereIs(const State &s, const Val &to) const {
  if (to.kind != Kind::kPointer || NameOfMemory(s, to) != layout_.headers) {
    return "";
  }
  for (const FieldDecl *field : layout_.ring->getDefinition()->fields()) {
    if (OffsetOf(field) == to.n) {
      return field->getName().str();
    }
  }
  return "";
}

RingRunner::Outcomes RingRunner::Copy(State s, const std::string &to,
                                      const std::string &what,
                                      const Val &error) {
  if (to.empty() || what.empty()) {
    Refuse("it copies out what is not followed, or to where is not");
  }
  Outcomes out;
  State failed = s;
  s.copied.push_back(absl::StrCat(to, "=", what));
  out.push_back({.state = std::move(s), .returned = Val::Int(0)});
  out.push_back({.state = std::move(failed), .returned = error});
  return out;
}

// memset of a whole variable to 0; whether it is one.
bool Clears(State &s, const std::vector<Val> &given,
            const clang::ASTContext &context) {
  const Val &to = given[0];
  if (to.kind != Kind::kPointer || to.n != 0 || !s.IsLocal(to.base) ||
      !given[1].IsZero() || given[2].kind != Kind::kInt ||
      given[2].n != SizeOf(s.bases.at(to.base).var->getType(), context)) {
    return false;
  }
  s.EraseCells([&](const auto &cell) { return cell.first.first == to.base; });
  s.bases.at(to.base).zeroed = true;
  s.bases.at(to.base).lost.clear();
  return true;
}

std::optional<RingRunner::Outcomes> RingRunner::Known(
    State &s, std::string_view name, const CallExpr *absl_nonnull e,
    const std::vector<Val> &given) {
  if (name == "copy_to_user") {
    std::string to = WhereIs(s, given[0]);
    std::string what = WhatIs(s, given[1], given[2]);
    // It returns how many bytes it did not copy, and the size of what WhatIs
    // knows is that of a struct, or of an argument.
    return Copy(std::move(s), to, what, Val::NonZero(layout_.size_width));
  }
  if (name == "io_buffer_register_bvec") {
    CallOther(s, name, given);
    return Copy(std::move(s), std::string(kBuffer), std::string(kPages),
                Val::NonZero());
  }
  if ((name == "memset" || name == "__builtin_memset") &&
      Clears(s, given, Context())) {
    Outcomes out;
    out.push_back({.state = std::move(s), .returned = given[0]});
    return out;
  }
  bool pages = name == "fuse_copy_pages" || name == "fuse_copy_folios";
  return pages || name == "fuse_copy_one"
             ? std::optional(CopyToPayload(std::move(s), pages, e, given))
             : std::nullopt;
}

// Has the field `name` of `cs`, the first argument of `e`, be `is`.
void SetFlag(State &s, const CallExpr &e, const Val &cs, std::string_view name,
             bool is) {
  if (const FieldDecl *flag =
          FieldNamed(RecordOf(e.getArg(0)->getType()), name)) {
    s.Put({cs.base, PlaceOf(flag)}, WidthOf(flag), Val::Int(is ? 1 : 0));
  }
}

RingRunner::Outcomes RingRunner::CopyToPayload(State s, bool pages,
                                               const CallExpr *absl_nonnull e,
                                               const std::vector<Val> &given) {
  std::optional<bool> skips = FlagOf(s, given[0], kSkips, /*without=*/false);
  std::string what;
  if (pages) {
    // The last argument's size is how many bytes the pages have.
    std::string last =
        Loaded(layout_.args,
               layout_.in_args + ((shape_.arguments - 1) * layout_.argument) +
                   layout_.size,
               layout_.size_width);
    what = NameOfValue(s, given[1]) == last ? std::string(kPages) : "";
  } else {
    what = WhatIs(s, given[1], given[2]);
  }
  if (!skips.has_value()) {
    Refuse("whether it copies the pages is not known");
    return {};
  }
  if (FlagOf(s, given[0], kWrites, /*without=*/std::nullopt) != true) {
    Refuse("it may copy to the request what is in the ring's memory");
    return {};
  }
  // It stores in the copy state, and in the ring where that says (ring.h).
  for (int base : s.Give(given)) {
    if (s.IsLocal(base)) {
      s.Lose(base);
    }
  }
  s.DropShared();
  SetFlag(s, *e, given[0], kSkips, *skips);
  SetFlag(s, *e, given[0], kWrites, true);
  if (!pages || !*skips) {
    return Copy(std::move(s), std::string(kPayload), what, Val::NonZero());
  }
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = Val::Int(0)});
  return out;
}

RingRunner::Outcomes RingRunner::Call(State s, const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const FunctionDecl *callee = e->getDirectCallee();
  std::string_view name = callee == nullptr ? "" : NameOf(callee);
  if (std::optional<Outcomes> known = Known(s, name, e, given)) {
    return *std::move(known);
  }
  const FuseFunction *ours = program_.Ours(callee);
  if (ours != nullptr) {
    return Run(ours->decl, given, std::move(s));
  }
  Val returned =
      name == "__builtin_expect" ? given[0] : CallOther(s, name, given);
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

absl::btree_set<std::vector<std::string>> RingRunner::Copied(
    const FuseFunction &f) {
  State s;
  std::vector<Val> arguments;
  for (const clang::ParmVarDecl *parameter : f.decl->parameters()) {
    std::string name;
    if (IsRecord(parameter->getType(), "fuse_req")) {
      name = kRequest;
    } else if (IsRecord(parameter->getType(), "fuse_ring_ent")) {
      name = kEntry;
    }
    // Nobody else has either (ring.h).
    bool known = !name.empty();
    arguments.push_back(
        s.New({.nonzero = known, .own = known, .field = std::move(name)}));
  }
  absl::btree_set<std::vector<std::string>> copied;
  for (const Outcome &one : Run(f.decl, arguments, std::move(s))) {
    if (one.state.Truth(one.returned) != true) {
      copied.insert(one.state.copied);
    }
  }
  return copied;
}

// What a path must copy of a request of `shape`, whose pages the daemon has in
// a buffer of the ring's when `buffer`.
std::vector<std::string> Expected(const Shape &shape, bool buffer) {
  std::vector<std::string> all;
  if (buffer) {
    all.push_back(absl::StrCat(kBuffer, "=", kPages));
  }
  if (shape.arguments > 0 && !shape.no_first) {
    all.push_back(absl::StrCat("op_in=", Argument(0)));
  }
  for (int i = 1; i < shape.arguments; ++i) {
    bool pages = shape.pages && i == shape.arguments - 1;
    if (!pages || !buffer) {
      all.push_back(absl::StrCat(kPayload, "=",
                                 pages ? std::string(kPages) : Argument(i)));
    }
  }
  all.push_back(absl::StrCat("ring_ent_in_out=commit_id:in.h.unique,flags:",
                             buffer ? 1 : 0));
  all.push_back(absl::StrCat("in_out=", kHeader));
  return all;
}

// How `shape` reads in a refusal.
std::string TextOf(const Shape &shape) {
  return absl::StrCat("of ", shape.arguments, " arguments",
                      shape.pages ? " with pages" : "",
                      shape.no_first ? ", the first of no size" : "",
                      shape.zero_copy ? ", by zero copy" : "");
}

// Each request, as far as what is copied turns on it.
std::vector<Shape> ShapesOf(const Layout &layout) {
  std::vector<Shape> shapes;
  std::vector<bool> zero_copies = {false};
  if (layout.zero_copy) {
    zero_copies.push_back(true);
  }
  for (int arguments = 0; arguments <= layout.count; ++arguments) {
    for (bool pages : {false, true}) {
      for (bool no_first : {false, true}) {
        for (bool zero_copy : zero_copies) {
          shapes.push_back({.arguments = arguments,
                            .pages = pages,
                            .no_first = no_first,
                            .zero_copy = zero_copy});
        }
      }
    }
  }
  return shapes;
}

// Why `f` does not put each request on the ring as Expected has it; empty when
// it does.
std::string WhyNot(const FuseProgram &program, const FuseFunction &f,
                   const Layout &layout) {
  for (const Shape &shape : ShapesOf(layout)) {
    RingRunner runner(program, layout, shape);
    absl::btree_set<std::vector<std::string>> copied = runner.Copied(f);
    if (!runner.why().empty()) {
      return absl::StrCat(TextOf(shape), ": ", runner.why());
    }
    // Which of the two it is turns on the opcode too.
    absl::btree_set<std::vector<std::string>> expected = {
        Expected(shape, /*buffer=*/false)};
    if (shape.zero_copy) {
      expected.insert(Expected(shape, /*buffer=*/true));
    }
    if (copied != expected) {
      std::vector<std::string> ways;
      absl::c_transform(copied, std::back_inserter(ways),
                        [](const std::vector<std::string> &way) {
                          return absl::StrJoin(way, ", ");
                        });
      return absl::StrCat(TextOf(shape), ", it copies ",
                          ways.empty() ? "none" : absl::StrJoin(ways, "; or "));
    }
  }
  return "";
}

const clang::RecordDecl *absl_nullable ParameterOf(const FuseFunction &f,
                                                   std::string_view record) {
  for (const clang::ParmVarDecl *parameter : f.decl->parameters()) {
    if (IsRecord(parameter->getType(), record)) {
      return RecordOf(parameter->getType())->getDefinition();
    }
  }
  return nullptr;
}

// Whether one of `led` calls the kernel's copy to user memory.
bool CopiesToUser(const absl::flat_hash_set<const FuseFunction *> &led) {
  return absl::c_any_of(led, [](const FuseFunction *absl_nonnull f) {
    return absl::c_any_of(f->stmts, [](const clang::Stmt *absl_nonnull s) {
      const FunctionDecl *callee = CalleeOf(s);
      return callee != nullptr && NameOf(callee) == "copy_to_user";
    });
  });
}

// Whether `f` itself has a request's header.
bool HasHeader(const FuseFunction &f) {
  return absl::c_any_of(f.stmts, [](const clang::Stmt *absl_nonnull s) {
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
    return member != nullptr &&
           IsRecord(FieldOf(member)->getType(), "fuse_in_header");
  });
}

// The row of `f`, which puts a request's header on the ring.
std::string RowOf(std::string_view kernel, const FuseProgram &program,
                  const FuseFunction &f) {
  std::optional<Layout> layout =
      LayoutOf(ParameterOf(f, "fuse_req"), ParameterOf(f, "fuse_ring_ent"));
  std::string why = "a request, or an entry, is not as it was known";
  std::string_view zero_copy = "-";
  if (layout.has_value()) {
    why = WhyNot(program, f, *layout);
    if (layout->zero_copy) {
      zero_copy = "flags:1, and a registered buffer in the place of the pages";
    }
  }
  if (!why.empty()) {
    return absl::StrCat(
        kernel, " ", f.where,
        " not derived: where a request goes on the ring: ", why);
  }
  return absl::StrCat(
      kernel, " ring ", f.where,
      " | in_out=in.h | op_in=in_args[0], where it has a size | "
      "payload=in_args[1] and on, the last by pages with in_pages | "
      "ring_ent_in_out=commit_id:in.h.unique,flags:0 | zero copy=",
      zero_copy);
}

// Each function that puts some of a request on the ring, and what it calls.
using Puts = std::vector<
    std::pair<const FuseFunction *, absl::flat_hash_set<const FuseFunction *>>>;

// Refuses each that copies to an entry of the ring and that none of `puts`
// calls.
void AddStray(std::string_view kernel, const FuseProgram &program,
              const Puts &puts, std::vector<std::string> &rows) {
  for (const auto &f : program.functions()) {
    if (ParameterOf(*f, "fuse_ring_ent") != nullptr &&
        CopiesToUser({f.get()}) && absl::c_none_of(puts, [&](const auto &put) {
          return put.second.contains(f.get());
        })) {
      rows.push_back(absl::StrCat(
          kernel, " ", f->where,
          " not derived: where a request goes on the ring: it copies to the "
          "ring, and no request is given to it"));
    }
  }
}

}  // namespace

std::vector<std::string> RingRows(std::string_view kernel,
                                  std::span<clang::ASTContext *const> units,
                                  std::string_view root) {
  FuseProgram program(units, root);
  std::vector<std::string> rows;
  Puts puts;
  // What those that have its header call.
  absl::flat_hash_set<const FuseFunction *> parts;
  for (const auto &f : program.functions()) {
    absl::flat_hash_set<const FuseFunction *> led = program.LedToBy(*f);
    if (ParameterOf(*f, "fuse_req") == nullptr ||
        ParameterOf(*f, "fuse_ring_ent") == nullptr || !CopiesToUser(led)) {
      continue;
    }
    if (HasHeader(*f)) {
      absl::c_copy_if(
          led, std::inserter(parts, parts.end()),
          [&](const FuseFunction *absl_nonnull one) { return one != f.get(); });
    }
    puts.emplace_back(f.get(), std::move(led));
  }
  for (const auto &[f, led] : puts) {
    if (parts.contains(f)) {
      continue;
    }
    if (HasHeader(*f)) {
      rows.push_back(RowOf(kernel, program, *f));
    } else if (absl::c_none_of(led, [](const FuseFunction *absl_nonnull one) {
                 return HasHeader(*one);
               })) {
      rows.push_back(absl::StrCat(
          kernel, " ", f->where,
          " not derived: where a request goes on the ring: it copies some of "
          "one, and not its header"));
    }
  }
  AddStray(kernel, program, puts, rows);
  return rows;
}

}  // namespace dcfs

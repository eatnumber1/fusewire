// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/argument_fields.h"

#include <cstdint>
#include <iterator>
#include <memory>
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
#include "absl/container/flat_hash_map.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/ParentMap.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/Analyses/Dominators.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/counted_code.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::BinaryOperator;
using clang::CastExpr;
using clang::Expr;
using clang::FieldDecl;
using clang::FunctionDecl;
using clang::MemberExpr;
using clang::QualType;
using clang::RecordDecl;
using clang::Stmt;
using clang::VarDecl;

// Whether the header calls `record` as it does the struct of a request. That of
// what the daemon gives an ioctl may be called so too.
bool IsNamedAsSent(const RecordDecl *absl_nonnull record) {
  return absl::EndsWith(record->getName(), "_in");
}

// The record that `type` itself is, or is an array of.
const RecordDecl *absl_nullable RecordIn(QualType type) {
  const RecordDecl *record =
      type->getBaseElementTypeUnsafe()->getAsRecordDecl();
  return record == nullptr ? nullptr : record->getDefinition();
}

// Where a struct has a field, in bytes, and STRUCT.FIELD where it is one of a
// request's struct.
struct Leaf {
  std::string name = {};
  PathRange bytes = {};
};

// Whether what is in `s` may be run without what is before it.
bool HasLabel(const Stmt *absl_nonnull s) {
  Statements parts;
  parts.TraverseStmt(s);
  return absl::c_any_of(parts.all, [](const Stmt *absl_nonnull one) {
    return llvm::isa<clang::LabelStmt, clang::SwitchCase>(one);
  });
}

// A function, with what each of its statements is a part of.
class Body {
 public:
  explicit Body(const FuseFunction &f) : f_(f), parents_(f.decl->getBody()) {}

  const FuseFunction &f() const { return f_; }
  const clang::ASTContext &context() const { return f_.decl->getASTContext(); }
  const clang::ParentMap &parents() const { return parents_; }
  // What `s` is a part of; null for what is not run, as the operand of typeof.
  const Stmt *absl_nullable Parent(const Stmt *absl_nonnull s) const {
    return parents_.getParentIgnoreParens(s);
  }
  // The same, past each conversion.
  const Stmt *absl_nullable UseOf(const Stmt *absl_nonnull s) const {
    const Stmt *use = Parent(s);
    while (llvm::isa_and_nonnull<CastExpr>(use)) {
      use = Parent(use);
    }
    return use;
  }

  // The conditions of each `if` that `s` is in, as rows say them.
  std::string When(const Stmt *absl_nonnull s) const {
    std::vector<std::string> when;
    for (const Stmt *up = parents_.getParent(s); up != nullptr;
         s = up, up = parents_.getParent(s)) {
      const auto *branch = llvm::dyn_cast<clang::IfStmt>(up);
      if (branch != nullptr && s != branch->getCond() && !HasLabel(s)) {
        when.push_back(absl::StrCat(s == branch->getElse() ? "not " : "",
                                    WrittenAs(*branch->getCond(), context())));
      }
    }
    absl::c_reverse(when);
    return when.empty() ? ""
                        : absl::StrCat(" when ", absl::StrJoin(when, " and "));
  }

 private:
  const FuseFunction &f_;
  clang::ParentMap parents_;
};

// Which statements of a function are run only after another.
class Order {
 public:
  explicit Order(const Body &body)
      : body_(body), paths_(PathBodyOf(body.f().decl)) {
    if (paths_->cfg == nullptr) {
      return;
    }
    tree_.buildDominatorTree(paths_->cfg.get());
    for (clang::CFGBlock *block : *paths_->cfg) {
      int number = 0;
      for (const clang::CFGElement &element : *block) {
        places_[element.castAs<clang::CFGStmt>().getStmt()] = {
            .block = block, .number = number++};
      }
    }
  }

  // Whether each use of `var` is a part of `first`, or run only after it.
  bool IsFirst(const Stmt *absl_nonnull first,
               const VarDecl *absl_nonnull var) const {
    auto start = places_.find(first);
    if (start == places_.end()) {
      return false;
    }
    Statements parts;
    parts.TraverseStmt(first);
    return absl::c_all_of(body_.f().stmts, [&](const Stmt *absl_nonnull s) {
      const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
      return ref == nullptr || ref->getDecl() != var ||
             body_.Parent(ref) == nullptr ||
             llvm::isa<clang::UnaryExprOrTypeTraitExpr>(body_.Parent(ref)) ||
             absl::c_linear_search(parts.all, s) || IsAfter(s, start->second);
    });
  }

  // Whether no way through the function goes past `first`.
  bool IsOnEachWay(const Stmt *absl_nonnull first) const {
    return tree_.dominates(places_.at(first).block, &paths_->cfg->getExit());
  }

 private:
  struct Place {
    clang::CFGBlock *absl_nonnull block;
    int number;
  };

  bool IsAfter(const Stmt *absl_nullable s, const Place &before) const {
    while (s != nullptr && !places_.contains(s)) {
      s = body_.parents().getParent(s);
    }
    if (s == nullptr) {
      return false;  // it is in no block, as the value of a `case`
    }
    const Place &at = places_.at(s);
    return at.block == before.block ? before.number < at.number
                                    : tree_.dominates(before.block, at.block);
  }

  const Body &body_;
  absl_nonnull std::unique_ptr<PathBody> paths_;
  clang::CFGDomTree tree_;
  absl::flat_hash_map<const Stmt *, Place> places_;
};

// Whether `e` is where an argument of a request has its address.
bool IsSent(const Expr *absl_nonnull e) {
  const MemberExpr *field = MemberOf(e);
  return field != nullptr && NameOfField(FieldOf(field)) == "fuse_in_arg.value";
}

// The record that `e` points to; null for none.
const RecordDecl *absl_nullable PointedToBy(const Expr *absl_nonnull e) {
  QualType type = e->IgnoreParenCasts()->getType();
  return type->isPointerType() ? RecordIn(type->getPointeeType()) : nullptr;
}

// What `s` has fuse_copy_one copy, one way or the other; null for none.
const Expr *absl_nullable CopiedBy(const Stmt *absl_nonnull s) {
  const FunctionDecl *callee = CalleeOf(s);
  return callee != nullptr && NameOf(callee) == "fuse_copy_one"
             ? llvm::cast<clang::CallExpr>(s)->getArg(1)
             : nullptr;
}

// Whether `f` makes a request by hand (hand_built.h): it copies a header, a
// local, to the server, and so all else that it copies.
bool SendsByHand(const FuseFunction &f) {
  return absl::c_any_of(f.stmts, [](const Stmt *absl_nonnull s) {
    const Expr *copied = CopiedBy(s);
    const Expr *of =
        copied == nullptr ? nullptr : AddressedBy(copied->IgnoreParenCasts());
    return of != nullptr && NamedVariable(of) != nullptr &&
           IsRecord(of->getType(), "fuse_in_header");
  });
}

// Whether `use` is no more than that what it is made of is read.
bool IsLoad(const Stmt *absl_nullable use) {
  const auto *cast = llvm::dyn_cast_or_null<CastExpr>(use);
  return cast != nullptr && cast->getCastKind() == clang::CK_LValueToRValue;
}

// What `s`, of a function that sends `by_hand` or not, sends from, if it does;
// null for none.
const Expr *absl_nullable SentFrom(const Stmt *absl_nonnull s, bool by_hand) {
  if (const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
      assign != nullptr && assign->isAssignmentOp() &&
      IsSent(assign->getLHS())) {
    return assign->getRHS();
  }
  const auto *list = llvm::dyn_cast<clang::InitListExpr>(s);
  const clang::FieldDecl *value =
      list != nullptr && list->isSemanticForm() &&
              IsRecord(list->getType(), "fuse_in_arg")
          ? FieldNamed(RecordIn(list->getType()), "value")
          : nullptr;
  if (value != nullptr) {
    return list->getInit(value->getFieldIndex());
  }
  return by_hand ? CopiedBy(s) : nullptr;
}

// What a function sends by one statement.
struct Sent {
  std::vector<const RecordDecl *> records = {};
  // What it is sent from of which nobody knows what it points to.
  std::vector<const Expr *> unknown = {};
};

// Whether the type of `e` does not say what it points to: `void *`, or a
// number.
bool IsOfAnyType(const Expr *absl_nonnull e) {
  QualType type = e->IgnoreParenCasts()->getType();
  return type->isVoidPointerType() || type->isIntegerType();
}

// Whether row_gaps.txt names `e`, of any type, as left: a parameter, what
// krealloc gives for the `value` that was there before, and the address that a
// program gave for its own bytes.
bool IsLeft(const Expr *absl_nonnull e) {
  const VarDecl *var = NamedVariable(e);
  const FunctionDecl *callee = CalleeOf(e);
  return llvm::isa_and_nonnull<clang::ParmVarDecl>(var) ||
         (callee != nullptr && (absl::StartsWith(NameOf(callee), "krealloc_") ||
                                NameOf(callee) == "fuse_get_user_addr"));
}

// What `f` sends by `s`; `by_hand` as above.
Sent SentBy(const FuseFunction &f, const Stmt *absl_nonnull s, bool by_hand) {
  const Expr *from = SentFrom(s, by_hand);
  Sent sent;
  if (from == nullptr) {
    return sent;
  }
  const clang::ASTContext &context = f.decl->getASTContext();
  Sources sources = SourcesOf(from, f.stmts, context);
  sent.records.push_back(PointedToBy(from));
  for (const Expr *source : sources.found) {
    sent.records.push_back(PointedToBy(source));
  }
  std::erase(sent.records, nullptr);
  if (!IsOfAnyType(from)) {
    return sent;
  }
  absl::c_copy_if(
      sources.found, std::back_inserter(sent.unknown),
      [](const Expr *absl_nonnull e) { return IsOfAnyType(e) && !IsLeft(e); });
  absl::c_copy_if(sources.unknown, std::back_inserter(sent.unknown),
                  IsOfAnyType);
  // New memory, or NULL by a variable: who fills it does not say as what.
  if (sources.found.empty() &&
      ConstantOf(from->IgnoreParenCasts(), context) != 0) {
    sent.unknown.push_back(from);
  }
  return sent;
}

// What the part `path` of a request's struct, or what may have one in it when
// that is empty, has at first.
struct Part {
  const Expr *absl_nonnull e;
  QualType type;
  std::string path = {};
};

// What one function stores in one field, in the order of the source.
struct Stored {
  std::string where;
  std::vector<std::string> as = {};
};

class Arguments {
 public:
  Arguments(std::string_view kernel, const FuseProgram &program)
      : kernel_(kernel), program_(program) {}

  std::vector<std::string> Rows() &&;

 private:
  // Notes the structs that are sent, and so which ones have rows.
  void FindSent();
  void NoteSent(const FuseFunction &f, const Sent &sent);
  // Whether `record` is the struct of a request.
  bool IsArguments(const RecordDecl *absl_nonnull record) const {
    return sent_.contains(record->getName());
  }
  // The name of what is the part `path` of a request's struct, or of none when
  // that is empty, and is a `record` itself.
  std::string NameOfPart(std::string_view path,
                         const RecordDecl *absl_nonnull record) const {
    return path.empty() && IsArguments(record) ? record->getName().str()
                                               : std::string(path);
  }
  // The fields in `record` that are no record.
  std::vector<Leaf> LeavesOf(const RecordDecl *absl_nonnull record) const;
  // Whether `type` is, or has in it, a request's struct.
  bool Holds(QualType type);
  // Whether `type` is a pointer to one, or to such a pointer.
  bool HoldsAt(QualType type) {
    bool is_pointer = type->isPointerType();
    while (type->isPointerType()) {
      type = type->getPointeeType();
    }
    return is_pointer && Holds(type);
  }
  // Notes the fields of each request's struct in `record`, one that is made,
  // and those that have one place in a union.
  void AddFields(const RecordDecl &record);

  void Read(const Body &body);
  void ReadExpr(const Body &body, const Expr *absl_nonnull e);
  void UseField(const Body &body, const MemberExpr *absl_nonnull member);
  void UseWhole(const Body &body, const Expr *absl_nonnull e);
  void UseAddress(const Body &body, const CastExpr *absl_nonnull cast);
  void ReadDeclared(const Body &body, const clang::DeclStmt &declared);
  // Reads how `var`, which has such a struct, starts.
  void Declare(const Body &body, const VarDecl *absl_nonnull var);
  // `e` is what a struct of `type` has at first.
  void Start(const Body &body, const Expr *absl_nonnull e, QualType type);
  // The same of a part of one: adds the parts of that to `work`.
  void StartPart(const Body &body, const Part &part, std::vector<Part> &work);
  void StartUnion(const Body &body, const RecordDecl *absl_nonnull record,
                  const Part &part, std::vector<Part> &work);
  void Store(const Body &body, std::string_view field, std::string_view op,
             const Expr *absl_nonnull value);

  // Whether all of `var`, of `f`, or of what it points to, is made 0 before
  // anything else is done with it, by a call, or one that this makes.
  bool IsMadeZero(const FuseFunction &f, const VarDecl *absl_nonnull var) const;
  // Reads `cast`, which makes the address of such a struct another type's, or
  // the other way round.
  void GiveAddress(const Body &body, const CastExpr *absl_nonnull cast);
  void TakeAddress(const Body &body, const CastExpr *absl_nonnull cast);
  void ReadCall(const Body &body, const clang::CallExpr *absl_nonnull call);
  // Adds the rows of the field `name`.
  void AddRows(const std::string &name, const std::vector<Stored> &stored,
               std::vector<std::string> &rows);

  void Refuse(const Body &body, std::string_view why, const Stmt &s) {
    Refuse(body.f(), why, s);
  }
  void Refuse(const FuseFunction &f, std::string_view why, const Stmt &s) {
    refused_.insert(absl::StrCat(f.where, ": ", why, " `",
                                 SourceText(s, f.decl->getASTContext()), "`"));
  }

  std::string kernel_;
  const FuseProgram &program_;
  absl::btree_set<std::string> sent_;
  absl::flat_hash_map<const RecordDecl *, bool> holds_;
  // By STRUCT.FIELD: every field of the structs that are used, and what is
  // stored in it; and those of other structs at the same place of a union.
  absl::btree_map<std::string, std::vector<Stored>> fields_;
  absl::btree_map<std::string, absl::btree_set<std::string>> shared_;
  // The other structs that are sent, and by whom.
  absl::btree_map<std::string, absl::btree_set<std::string>> without_;
  absl::btree_set<std::string> refused_;
};

void Arguments::FindSent() {
  for (const auto &f : program_.functions()) {
    bool by_hand = SendsByHand(*f);
    for (const Stmt *s : f->stmts) {
      NoteSent(*f, SentBy(*f, s, by_hand));
    }
  }
}

void Arguments::NoteSent(const FuseFunction &f, const Sent &sent) {
  for (const Expr *from : sent.unknown) {
    Refuse(f, "it is not known what is sent from", *from);
  }
  for (const RecordDecl *record : sent.records) {
    std::string name = record->getName().str();
    if (IsNamedAsSent(record)) {
      sent_.insert(name);
    } else if (name != "fuse_in_header") {  // whose rows header_fields.h makes
      without_[name].insert(f.where);
    }
  }
}

std::vector<Leaf> Arguments::LeavesOf(
    const RecordDecl *absl_nonnull record) const {
  struct In {
    const RecordDecl *absl_nonnull record;
    std::string path = {};
    int64_t at = 0;
    int64_t more = 0;  // the bytes of an array after its first element
  };
  std::vector<Leaf> leaves;
  std::vector<In> work = {{.record = record}};
  while (!work.empty()) {
    In in = std::move(work.back());
    work.pop_back();
    std::string path = NameOfPart(in.path, in.record);
    for (const FieldDecl *field : in.record->fields()) {
      std::string name =
          path.empty() ? "" : absl::StrCat(path, ".", field->getName().str());
      const clang::ASTContext &context = field->getASTContext();
      int64_t from = in.at + OffsetOf(field);
      int64_t size = SizeOf(field->getType(), context);
      if (const RecordDecl *inner = RecordIn(field->getType())) {
        int64_t one = SizeOf(context.getCanonicalTagType(inner), context);
        work.push_back({.record = inner,
                        .path = name,
                        .at = from,
                        .more = in.more + size - one});
      } else {
        leaves.push_back(
            {.name = name,
             .bytes = {.from = from, .to = from + size + in.more}});
      }
    }
  }
  return leaves;
}

bool Arguments::Holds(QualType type) {
  const RecordDecl *record = RecordIn(type);
  if (record == nullptr) {
    return false;
  }
  auto [known, is_new] = holds_.try_emplace(record, false);
  if (is_new) {
    known->second = absl::c_any_of(
        LeavesOf(record), [](const Leaf &leaf) { return !leaf.name.empty(); });
  }
  return known->second;
}

void Arguments::AddFields(const RecordDecl &record) {
  std::vector<Leaf> leaves = LeavesOf(&record);
  for (const Leaf &leaf : leaves) {
    if (leaf.name.empty()) {
      continue;
    }
    fields_.try_emplace(leaf.name);
    for (const Leaf &other : leaves) {
      if (other.name != leaf.name && other.bytes.Meets(leaf.bytes)) {
        shared_[leaf.name].insert(other.name);
      }
    }
  }
}

void Arguments::Store(const Body &body, std::string_view field,
                      std::string_view op, const Expr *absl_nonnull value) {
  std::vector<Stored> &stored = fields_[field];
  if (stored.empty() || stored.back().where != body.f().where) {
    stored.push_back({.where = body.f().where});
  }
  stored.back().as.push_back(
      absl::StrCat(op, WrittenAs(*value, body.context()), body.When(value)));
}

// ---- How a struct starts ----

void Arguments::StartUnion(const Body &body,
                           const RecordDecl *absl_nonnull record,
                           const Part &part, std::vector<Part> &work) {
  const auto *list = llvm::dyn_cast<clang::InitListExpr>(part.e);
  const FieldDecl *first = list == nullptr ? *record->field_begin()
                                           : list->getInitializedFieldInUnion();
  // What only another member has keeps what was there (C11 6.7.9p10, p21).
  for (const Leaf &leaf : LeavesOf(record)) {
    if (!leaf.name.empty() &&
        leaf.bytes.to > SizeOf(first->getType(), body.context())) {
      refused_.insert(absl::StrCat(body.f().where, ": ", leaf.name,
                                   " may not be 0 at first, in a union"));
    }
  }
  work.push_back({.e = list == nullptr ? part.e : list->getInit(0),
                  .type = first->getType()});
}

void Arguments::StartPart(const Body &body, const Part &part,
                          std::vector<Part> &work) {
  const auto *list = llvm::dyn_cast<clang::InitListExpr>(part.e);
  bool is_zero = llvm::isa<clang::ImplicitValueInitExpr>(part.e);
  const RecordDecl *record = part.type->getAsRecordDecl();
  if (record == nullptr && !part.path.empty()) {
    if (!is_zero) {
      Store(body, part.path, "", part.e);
    }
    return;
  }
  if (record == nullptr || (list == nullptr && !is_zero)) {
    Refuse(body, "a struct starts as", *part.e);
    return;
  }
  record = record->getDefinition();
  if (record->isUnion()) {
    StartUnion(body, record, part, work);
    return;
  }
  std::string path = NameOfPart(part.path, record);
  unsigned number = 0;
  for (const FieldDecl *field : record->fields()) {
    const Expr *value = is_zero ? part.e : list->getInit(number++);
    if (!path.empty()) {
      work.push_back({.e = value,
                      .type = field->getType(),
                      .path = absl::StrCat(path, ".", field->getName().str())});
    } else if (Holds(field->getType())) {
      work.push_back({.e = value, .type = field->getType()});
    }
  }
}

void Arguments::Start(const Body &body, const Expr *absl_nonnull e,
                      QualType type) {
  std::vector<Part> work = {{.e = e, .type = type}};
  while (!work.empty()) {
    Part part = std::move(work.back());
    work.pop_back();
    StartPart(body, part, work);
  }
}

// Whether `e` is the address of the struct that `var` is, or points to.
bool IsAddressOf(const Expr *absl_nonnull e, const VarDecl *absl_nonnull var) {
  const Expr *of =
      var->getType()->isPointerType() ? e : AddressedBy(e->IgnoreParenCasts());
  return of != nullptr && NamedVariable(of) == var;
}

// One of the arguments of a request that is a variable of the function.
struct Argument {
  const VarDecl *absl_nonnull request;
  int64_t number;

  bool operator==(const Argument &other) const = default;
};

// The one that `field` is a field of; none where that is not known.
std::optional<Argument> ArgumentOf(const MemberExpr *absl_nonnull field,
                                   const clang::ASTContext &context) {
  const auto *one = llvm::dyn_cast<clang::ArraySubscriptExpr>(
      field->getBase()->IgnoreParenImpCasts());
  const MemberExpr *list = one == nullptr ? nullptr : MemberOf(one->getBase());
  const VarDecl *request = list == nullptr || list->isArrow()
                               ? nullptr
                               : NamedVariable(list->getBase());
  std::optional<int64_t> number =
      request == nullptr ? std::nullopt : ConstantOf(one->getIdx(), context);
  if (!number.has_value()) {
    return std::nullopt;
  }
  return Argument{.request = request, .number = *number};
}

// The one that `s` gives an address to; none where it does something else.
std::optional<Argument> GivenAnAddress(const Stmt *absl_nonnull s,
                                       const clang::ASTContext &context) {
  const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
  const MemberExpr *value = assign == nullptr || !IsSent(assign->getLHS())
                                ? nullptr
                                : MemberOf(assign->getLHS());
  return value == nullptr ? std::nullopt : ArgumentOf(value, context);
}

// The arguments that send the struct `var`; none where its address may go
// elsewhere, but to a memset.
std::vector<Argument> SentAs(const Body &body,
                             const VarDecl *absl_nonnull var) {
  std::vector<Argument> sent;
  for (const Stmt *s : body.f().stmts) {
    const auto *address = llvm::dyn_cast<clang::UnaryOperator>(s);
    const Stmt *use = address == nullptr || !IsAddressOf(address, var)
                          ? nullptr
                          : body.UseOf(address);
    if (use == nullptr) {
      continue;
    }
    const FunctionDecl *callee = CalleeOf(use);
    if (callee != nullptr && NameOf(callee) == "memset") {
      continue;
    }
    std::optional<Argument> at = GivenAnAddress(use, body.context());
    if (!at.has_value()) {
      return {};
    }
    sent.push_back(*at);
  }
  return sent;
}

// Whether `s` stores in an argument, or in a request, as a whole.
bool MakesArgument(const Stmt *absl_nonnull s) {
  const auto *list = llvm::dyn_cast<clang::InitListExpr>(s);
  const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
  return (list != nullptr && IsRecord(list->getType(), "fuse_in_arg")) ||
         (assign != nullptr && (IsRecord(assign->getType(), "fuse_in_arg") ||
                                IsRecord(assign->getType(), "fuse_args")));
}

// Whether each of `sent` has the size that `bytes` is, and no other. What a
// function that is given the request makes of a size is not asked: as in the
// `derived` rows, it is what this one has when it sends it.
bool HaveSize(const Body &body, const std::vector<Argument> &sent,
              const VarDecl *absl_nonnull bytes) {
  std::vector<Argument> sized;
  for (const Stmt *s : body.f().stmts) {
    if (MakesArgument(s)) {
      return false;
    }
    const auto *size = llvm::dyn_cast<MemberExpr>(s);
    if (size == nullptr || NameOfField(FieldOf(size)) != "fuse_in_arg.size" ||
        IsLoad(body.Parent(size))) {
      continue;
    }
    std::optional<Argument> at = ArgumentOf(size, body.context());
    if (at.has_value() && !absl::c_linear_search(sent, *at)) {
      continue;
    }
    const auto *assign =
        llvm::dyn_cast_or_null<BinaryOperator>(body.Parent(size));
    if (!at.has_value() || assign == nullptr ||
        assign->getOpcode() != clang::BO_Assign ||
        NamedVariable(assign->getRHS()) != bytes) {
      return false;
    }
    sized.push_back(*at);
  }
  return !sent.empty() && absl::c_all_of(sent, [&](const Argument &one) {
    return absl::c_linear_search(sized, one);
  });
}

// Whether `size` is all of the struct that `var` is or points to, or as many
// bytes as each argument says that sends it, by a parameter that keeps its
// value: fuse_rename_common sends one of two structs.
bool IsAllThatIsSent(const Body &body, const Expr *absl_nonnull size,
                     const VarDecl *absl_nonnull var) {
  QualType type = var->getType();
  if (ConstantOf(size, body.context()) ==
      SizeOf(type->isPointerType() ? type->getPointeeType() : type,
             body.context())) {
    return true;
  }
  const auto *bytes =
      llvm::dyn_cast_or_null<clang::ParmVarDecl>(NamedVariable(size));
  return bytes != nullptr && !type->isPointerType() &&
         absl::c_all_of(body.f().stmts,
                        [&](const Stmt *absl_nonnull s) {
                          const auto *ref =
                              llvm::dyn_cast<clang::DeclRefExpr>(s);
                          return ref == nullptr || ref->getDecl() != bytes ||
                                 IsLoad(body.Parent(ref));
                        }) &&
         HaveSize(body, SentAs(body, var), bytes);
}

// Whether `call`, of `body`, is a memset that makes the struct of `var` 0.
bool ClearsIt(const Body &body, const clang::CallExpr *absl_nonnull call,
              const VarDecl *absl_nonnull var) {
  const FunctionDecl *callee = call->getDirectCallee();
  return callee != nullptr && NameOf(callee) == "memset" &&
         IsAddressOf(call->getArg(0), var) &&
         ConstantOf(call->getArg(1), body.context()) == 0 &&
         IsAllThatIsSent(body, call->getArg(2), var);
}

// The parameter of the function of fs/fuse that `call` calls which is given the
// address of the struct of `var`; null for none.
const clang::ParmVarDecl *absl_nullable GivenItBy(
    const FuseProgram &program, const clang::CallExpr *absl_nonnull call,
    const VarDecl *absl_nonnull var) {
  const FuseFunction *ours = program.Ours(call->getDirectCallee());
  if (ours == nullptr) {
    return nullptr;
  }
  for (unsigned i = 0; i < ours->decl->getNumParams(); ++i) {
    if (IsAddressOf(call->getArg(i), var)) {
      return ours->decl->getParamDecl(i);
    }
  }
  return nullptr;
}

// What a function does with a struct before anything else: makes it 0, or gives
// its address to the parameter `given` of `to`, one of fs/fuse. Or neither.
struct FirstUse {
  bool clears = false;
  const clang::ParmVarDecl *absl_nullable given = nullptr;
  const FuseFunction *absl_nullable to = nullptr;
};

FirstUse FirstUseOf(const FuseProgram &program, const Body &body,
                    const VarDecl *absl_nonnull var) {
  Order order(body);
  for (const Stmt *s : body.f().stmts) {
    const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
    if (call == nullptr) {
      continue;
    }
    FirstUse use = {.clears = ClearsIt(body, call, var),
                    .given = GivenItBy(program, call, var),
                    .to = program.Ours(call->getDirectCallee())};
    // A caller reads on, however this one returns.
    if ((use.clears || use.given != nullptr) && order.IsFirst(call, var) &&
        (!llvm::isa<clang::ParmVarDecl>(var) || order.IsOnEachWay(call))) {
      return use;
    }
  }
  return {};
}

bool Arguments::IsMadeZero(const FuseFunction &f,
                           const VarDecl *absl_nonnull var) const {
  // fuse_lk_fill makes 0 what it is given, and so may one that it calls.
  constexpr int kDeep = 3;
  const FuseFunction *at = &f;
  for (int deep = 0; deep < kDeep; ++deep) {
    FirstUse first = FirstUseOf(program_, Body(*at), var);
    const clang::ParmVarDecl *given = first.given;
    if (given == nullptr) {
      return first.clears;
    }
    var = given;
    at = first.to;
  }
  return false;
}

void Arguments::Declare(const Body &body, const VarDecl *absl_nonnull var) {
  AddFields(*RecordIn(var->getType()));
  if (var->hasInit() && Order(body).IsFirst(var->getInit(), var)) {
    Start(body, var->getInit(), var->getType());
  } else if (!IsMadeZero(body.f(), var)) {
    refused_.insert(absl::StrCat(body.f().where, ": `", var->getName().str(),
                                 "` is not made 0 first"));
  }
}

// ---- How it is used ----

void Arguments::UseField(const Body &body,
                         const MemberExpr *absl_nonnull member) {
  std::string name = NameOfField(FieldOf(member));
  const Expr *part = member;
  const Stmt *use = body.Parent(part);
  while (const auto *in = llvm::dyn_cast_or_null<MemberExpr>(use)) {
    absl::StrAppend(&name, ".", FieldOf(in)->getName().str());
    part = in;
    use = body.Parent(part);
  }
  if (use == nullptr || llvm::isa<clang::UnaryExprOrTypeTraitExpr>(use)) {
    return;
  }
  // An operator that has the field itself, and not what was read of it, stores.
  const auto *assign = llvm::dyn_cast<BinaryOperator>(use);
  if (assign != nullptr && !part->getType()->isRecordType()) {
    Store(body, name,
          assign->isCompoundAssignmentOp()
              ? absl::StrCat(assign->getOpcodeStr().str(), " ")
              : "",
          assign->getRHS());
    return;
  }
  if (!IsLoad(use)) {
    Refuse(body, "a field is used as", *use);
  }
}

void Arguments::UseWhole(const Body &body, const Expr *absl_nonnull e) {
  const Stmt *use = body.Parent(e);
  // Of the unary operators a struct may have only `&`.
  if (use != nullptr &&
      !llvm::isa<clang::DeclStmt, clang::InitListExpr, MemberExpr,
                 clang::UnaryExprOrTypeTraitExpr, clang::UnaryOperator>(use)) {
    Refuse(body, "a struct is used as", *use);
  }
}

// Whether `e` is `x + 1`: what is there is no part of the struct at `x`.
bool IsPast(const Body &body, const Expr *absl_nonnull e) {
  const auto *sum = llvm::dyn_cast<BinaryOperator>(e->IgnoreParenCasts());
  return sum != nullptr && sum->getOpcode() == clang::BO_Add &&
         ConstantOf(sum->getRHS(), body.context()) == 1;
}

// Whether `to`, what an address is made another type for, changes nothing
// there, or only to 0.
bool OnlyReads(const Body &body, const Stmt *absl_nonnull to) {
  if (const auto *assign = llvm::dyn_cast<BinaryOperator>(to)) {
    return IsSent(assign->getLHS());
  }
  const FunctionDecl *callee = CalleeOf(to);
  if (callee == nullptr) {
    return false;
  }
  if (NameOf(callee) == "memset") {
    return ConstantOf(llvm::cast<clang::CallExpr>(to)->getArg(1),
                      body.context()) == 0;
  }
  return NameOf(callee) == "kfree" ||
         (CopiedBy(to) != nullptr && SendsByHand(body.f()));
}

void Arguments::GiveAddress(const Body &body,
                            const CastExpr *absl_nonnull cast) {
  const Stmt *use = body.UseOf(cast);
  if (!IsPast(body, cast) && !OnlyReads(body, use)) {
    Refuse(body, "an address is given to", *use);
  }
}

// Whether `cast` makes what a container_of gives, of a field of that type: what
// a struct that was made has in it.
bool IsAround(const Body &body, const CastExpr *absl_nonnull cast) {
  // In the form that the macro has no other conversion stands by itself.
  const auto *value = llvm::dyn_cast_or_null<clang::StmtExpr>(
      body.parents().getParent(body.Parent(cast)));
  return value != nullptr &&
         CanonicalContainerOf(value, body.context()).has_value();
}

void Arguments::TakeAddress(const Body &body,
                            const CastExpr *absl_nonnull cast) {
  QualType to = cast->getType();
  while (to->isPointerType()) {
    to = to->getPointeeType();
  }
  AddFields(*RecordIn(to));
  if (IsAround(body, cast)) {
    return;
  }
  Sources sources =
      SourcesOf(cast->getSubExpr(), body.f().stmts, body.context());
  absl::c_copy(sources.unknown, std::back_inserter(sources.found));
  for (const Expr *source : sources.found) {
    Refuse(body, "a struct may be made, not as 0, by", *source);
  }
}

void Arguments::UseAddress(const Body &body,
                           const CastExpr *absl_nonnull cast) {
  auto pointee = [](QualType type) {
    return type->isPointerType() ? type->getPointeeType() : type;
  };
  QualType from = cast->getSubExpr()->getType();
  QualType to = cast->getType();
  if (to->isBooleanType() || body.Parent(cast) == nullptr ||
      cast->getCastKind() == clang::CK_LValueToRValue ||
      cast->getCastKind() == clang::CK_NullToPointer ||
      clang::ASTContext::hasSameUnqualifiedType(pointee(from), pointee(to))) {
    return;
  }
  if (HoldsAt(from)) {
    GiveAddress(body, cast);
  }
  if (HoldsAt(to)) {
    TakeAddress(body, cast);
  }
}

void Arguments::ReadCall(const Body &body,
                         const clang::CallExpr *absl_nonnull call) {
  if (program_.Ours(call->getDirectCallee()) == nullptr &&
      absl::c_any_of(call->arguments(), [&](const Expr *absl_nonnull one) {
        return HoldsAt(one->getType());
      })) {
    Refuse(body, "an address is given to", *call);
  }
}

void Arguments::ReadExpr(const Body &body, const Expr *absl_nonnull e) {
  const auto *member = llvm::dyn_cast<MemberExpr>(e);
  if (member != nullptr && IsArguments(FieldOf(member)->getParent())) {
    UseField(body, member);
    return;
  }
  if (const Stmt *use = member == nullptr ? nullptr : body.Parent(member);
      use != nullptr && IsSent(member) && !IsLoad(use) &&
      SentFrom(use, /*by_hand=*/false) == nullptr) {
    Refuse(body, "what is sent is said by", *use);
  }
  if (Holds(e->getType())) {
    UseWhole(body, e);
  }
  const auto *cast = llvm::dyn_cast<CastExpr>(e);
  if (cast != nullptr &&
      (HoldsAt(cast->getType()) || HoldsAt(cast->getSubExpr()->getType()))) {
    UseAddress(body, cast);
  }
  if (const auto *call = llvm::dyn_cast<clang::CallExpr>(e)) {
    ReadCall(body, call);
  }
  const auto *sum = llvm::dyn_cast<BinaryOperator>(e);
  if (llvm::isa<clang::ArraySubscriptExpr>(e)
          ? Holds(e->getType())
          : sum != nullptr && sum->isAdditiveOp() && HoldsAt(sum->getType()) &&
                !IsPast(body, sum)) {
    Refuse(body, "an address is computed as", *e);
  }
}

void Arguments::Read(const Body &body) {
  auto has_one = [&](const Stmt *absl_nonnull s) {
    QualType type = llvm::cast<Expr>(s)->getType();
    return Holds(type) || HoldsAt(type);
  };
  for (const Stmt *s : body.f().stmts) {
    if (const auto *e = llvm::dyn_cast<Expr>(s)) {
      // The text of a static_assert has no type.
      if (!e->getType().isNull()) {
        ReadExpr(body, e);
      }
    } else if (llvm::isa<clang::AsmStmt>(s) &&
               absl::c_any_of(s->children(), has_one)) {
      Refuse(body, "assembly is given a struct in", *s);
    }
    if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s)) {
      ReadDeclared(body, *declared);
    }
  }
}

void Arguments::ReadDeclared(const Body &body,
                             const clang::DeclStmt &declared) {
  for (const clang::Decl *d : declared.decls()) {
    const auto *var = llvm::dyn_cast<VarDecl>(d);
    if (var != nullptr && Holds(var->getType())) {
      Declare(body, var);
    }
  }
}

void Arguments::AddRows(const std::string &name,
                        const std::vector<Stored> &stored,
                        std::vector<std::string> &rows) {
  absl::btree_set<std::string> by;
  for (const Stored &one : stored) {
    by.insert(one.where);
    rows.push_back(absl::StrCat(kernel_, " ", one.where, " stores ", name,
                                " as ", absl::StrJoin(one.as, "; or ")));
  }
  absl::btree_set<std::string> as;
  for (const std::string &other : shared_[name]) {
    if (other.empty()) {
      refused_.insert(absl::StrCat(name, " shares its bytes in a union"));
    } else if (!fields_.at(other).empty()) {
      as.insert(other);
    }
  }
  std::string more =
      absl::StrCat(by.empty() ? "" : " | by=", absl::StrJoin(by, ", "),
                   as.empty() ? "" : " | as=", absl::StrJoin(as, ", "));
  rows.push_back(absl::StrCat(kernel_, " field ", name, " is 0",
                              more.empty() ? "" : " or stored", more));
}

std::vector<std::string> Arguments::Rows() && {
  FindSent();
  for (const auto &f : program_.functions()) {
    Read(Body(*f));
  }
  for (const VarDecl *var : program_.variables()) {
    if (Holds(var->getType())) {
      refused_.insert(absl::StrCat(program_.FileOf(var), ": `",
                                   var->getName().str(),
                                   "` is a struct at file scope"));
    }
  }
  std::vector<std::string> rows;
  for (const auto &[name, stored] : fields_) {
    AddRows(name, stored, rows);
  }
  for (const auto &[name, by] : without_) {
    rows.push_back(absl::StrCat(
        kernel_, " field ", name,
        " is sent and has no rows | by=", absl::StrJoin(by, ", ")));
  }
  for (const std::string &why : refused_) {
    rows.push_back(absl::StrCat(kernel_, " field not derived: ", why));
  }
  if (sent_.empty()) {
    rows.push_back(absl::StrCat(kernel_, " field not derived: none is sent"));
  }
  return rows;
}

}  // namespace

std::vector<std::string> ArgumentFieldRows(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::string_view root) {
  FuseProgram program(units, root);
  return Arguments(kernel, program).Rows();
}

}  // namespace dcfs

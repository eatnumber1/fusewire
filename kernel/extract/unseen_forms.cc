// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/unseen_forms.h"

#include <array>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/ParentMap.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/SourceLocation.h"
#include "clang/Basic/SourceManager.h"
#include "kernel/extract/bit_ops.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/stores.h"
#include "kernel/extract/syntax_gate.h"
#include "llvm/ADT/iterator_range.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::CallExpr;
using clang::Expr;
using clang::FunctionDecl;
using clang::InitListExpr;
using clang::MemberExpr;
using clang::Stmt;

constexpr std::string_view kFuse = "fs/fuse/";
constexpr std::string_view kMessages = "include/uapi/linux/fuse.h";

// The structs of fs/fuse whose initialisers the passes read: a request's
// arguments, what they are in, and tables of functions. And fuse_io_priv, of
// which no pass asks for a field.
constexpr auto kRead = std::to_array<std::string_view>(
    {"fuse_args", "fuse_args_pages", "fuse_arg", "fuse_in_arg", "fuse_io_args",
     "fuse_folio_desc", "fuse_fill_read_data", "fuse_fill_wb_data",
     "fuse_chan_param", "fuse_iqueue_ops", "fuse_io_priv"});
// Those that are not of fs/fuse, and have a field that a pass asks for.
constexpr auto kAsked =
    std::to_array<std::string_view>({"fuse_forget_one", "file"});

// The fields of the kernels of which an address goes where a store to it has no
// name, or `FIELD in FUNC` where that is so in one function only, and why no
// pass says less for it. One that is not here is refused, so a pass that begins
// to ask who stores one of these by its name has to take it out: a test says so
// (FieldsStoredUnseen).
constexpr auto kAddressed = std::to_array<std::string_view>({
    // init_flags.cc sees what WRITE_ONCE, smp_store_release and the assembly of
    // an architecture store in, and no other pass asks for these.
    "fuse_conn.congestion_threshold",
    "fuse_chan.congestion_threshold",
    "fuse_chan.initialized",
    "fuse_conn.ring",
    "fuse_chan.ring",
    "fuse_ring.ready",
    // syntax_gate.cc takes only a WRITE_ONCE of a constant table.
    "fuse_iqueue.ops",
    // No pass asks who stores these: the lists of syncfs and of the forgets,
    // the file of a passthrough, which attributes are old, the connection of an
    // open /dev/fuse, who has a SIGIO, what part of a folio a request is for,
    // how long a pattern of extents is.
    "fuse_conn.curr_bucket",
    "fuse_forget_link.next",
    "fuse_inode.fb",
    "fuse_inode.inval_mask",
    "fuse_dev.fc",
    "fuse_dev.chan",
    "fuse_iqueue.fasync",
    "fuse_args_pages.descs",
    "fuse_backing.cycle_length",
    // The number that ilookup5 gives back to fuse_inode_eq, which reads it.
    "fuse_inode_handle.nodeid in fuse_get_dentry",
    // That of the /dev/fuse that is mounted, and of no file of the mount.
    "file.private_data in fuse_fill_super",
    "file.private_data in fuse_dev_ioctl_sync_init",
});

// Those of kAddressed that init_flags.cc or syntax_gate.cc does ask for: a
// store to one has to be in sight of where its address is taken (IsStoreSeen).
constexpr auto kStoresSeen = std::to_array<std::string_view>({
    "fuse_conn.congestion_threshold",
    "fuse_chan.congestion_threshold",
    "fuse_chan.initialized",
    "fuse_conn.ring",
    "fuse_chan.ring",
    "fuse_ring.ready",
    "fuse_iqueue.ops",
});

// The fields of which one bit is stored by itself (bit_ops.h). One that is not
// here is refused, so a pass that asks who stores one of these by its name has
// to know those functions: a test says so (FieldsOfBits).
constexpr auto kBits =
    std::to_array<std::string_view>({"fuse_req.flags", "fuse_inode.state"});

// The fields that a function of fs/fuse stores a function in, and another
// calls: each other one is called only where it has what a table that is a
// variable of a file starts with, which is who the passes take it to be.
constexpr auto kFollowed = std::to_array<std::string_view>({
    // end_once.h is about this one.
    "fuse_args.end",
    // It has fuse_free_conn, which frees a connection that nobody has: no row
    // is about that.
    "fuse_conn.release",
});

// Whether all that `e` says is 0.
bool IsZero(const Expr *absl_nonnull e, const clang::ASTContext &context) {
  std::vector<const Expr *> left = {e};
  while (!left.empty()) {
    const Expr *one = left.back();
    left.pop_back();
    if (const auto *list = llvm::dyn_cast<InitListExpr>(one)) {
      absl::c_copy(list->inits(), std::back_inserter(left));
    } else if (!llvm::isa<clang::ImplicitValueInitExpr>(one) &&
               ConstantOf(one->IgnoreParenCasts(), context) != 0) {
      return false;
    }
  }
  return true;
}

// The struct that `m`, a member of a member, is in a variable of; null where it
// is in memory that a pointer leads to.
const clang::VarDecl *absl_nullable VariableAround(
    const MemberExpr *absl_nonnull m) {
  while (!m->isArrow()) {
    const MemberExpr *in = MemberOf(m->getBase());
    if (in == nullptr) {
      return NamedVariable(m->getBase());
    }
    m = in;
  }
  return nullptr;
}

// The fields of a pointer to a function that `s`, of a function, stores in, or
// that a struct which it makes starts with.
std::vector<std::string> GivenFunctions(const Stmt *absl_nonnull s) {
  std::vector<std::string> given;
  auto add = [&](const clang::FieldDecl *absl_nonnull field) {
    if (field->getType()->isFunctionPointerType()) {
      given.push_back(NameOfField(field));
    }
  };
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
  const MemberExpr *to = assign == nullptr || !assign->isAssignmentOp()
                             ? nullptr
                             : MemberOf(assign->getLHS());
  if (to != nullptr) {
    add(FieldOf(to));
  }
  const auto *list = llvm::dyn_cast<InitListExpr>(s);
  const clang::RecordDecl *made =
      list == nullptr ? nullptr : list->getType()->getAsRecordDecl();
  if (made != nullptr && !IsZero(list, made->getASTContext())) {
    absl::c_for_each(made->fields(), add);
  }
  return given;
}

// Finds the forms in one body, or one initialiser.
class Forms {
 public:
  // `body` is that of `by`, a function or a variable, and `given` are the
  // GivenFunctions of each function.
  Forms(const FuseProgram &fuse, const absl::btree_set<std::string> &given,
        const clang::NamedDecl &by, const Stmt *absl_nonnull body)
      : fuse_(fuse),
        given_(given),
        context_(by.getASTContext()),
        by_(by.getName()),
        body_(body),
        // ParentMap takes no const, and changes nothing.
        parents_(const_cast<Stmt *>(body)) {}

  void Check(const Stmt *absl_nonnull s);
  const absl::btree_set<std::string> &found() const { return found_; }

 private:
  void Refuse(const Stmt &s, std::string_view why) {
    found_.insert(absl::StrCat("`", SourceText(s, context_), "` ", why));
  }
  bool IsOfFuse(const clang::RecordDecl *absl_nonnull record) const {
    return absl::StartsWith(fuse_.FileOf(record), kFuse);
  }
  // Whether a pass may ask for a field of `type` by its name, and for no whole
  // struct.
  bool IsByField(clang::QualType type) const;
  void CheckCall(const CallExpr &call);
  // The same of `call`, which is by the field `by`.
  void CheckGiven(const CallExpr &call, const MemberExpr &by);
  // What is done with `m`, when it is a number or a pointer, or in an array of
  // them, is what a pass reads.
  void CheckField(const MemberExpr &m);
  const Expr *absl_nullable ScalarOf(const MemberExpr &m) const;
  void CheckAddress(const clang::UnaryOperator &e,
                    const clang::FieldDecl *absl_nonnull field);
  // `e` is of a struct that a pass asks for by its fields.
  void CheckWhole(const Expr &e);
  bool LeavesAsIs(const Expr *absl_nonnull address,
                  const Stmt *absl_nullable by) const;
  bool IsSeen(const Expr *absl_nonnull address) const;
  bool IsStoreSeen(const Expr *absl_nonnull address) const;
  std::vector<const Expr *> UsesAfter(const Expr *absl_nonnull address) const;
  bool IsOfHeader(clang::SourceLocation at) const;

  const FuseProgram &fuse_;
  const absl::btree_set<std::string> &given_;
  const clang::ASTContext &context_;
  std::string by_;
  const Stmt *absl_nonnull body_;
  clang::ParentMap parents_;
  absl::btree_set<std::string> found_;
};

bool Forms::IsByField(clang::QualType type) const {
  const clang::RecordDecl *record = type->getAsRecordDecl();
  if (record == nullptr) {
    return false;
  }
  std::string_view name = record->getName();
  return absl::c_linear_search(kAsked, name) ||
         (!name.empty() && IsOfFuse(record) &&
          !absl::c_linear_search(kRead, name));
}

// Whether a macro that is not of fs/fuse has what is at `at` in its own text.
bool Forms::IsOfHeader(clang::SourceLocation at) const {
  const clang::SourceManager &files = context_.getSourceManager();
  return at.isMacroID() &&
         !absl::StrContains(
             files.getPresumedLoc(files.getSpellingLoc(at)).getFilename(),
             kFuse);
}

// Whether `by`, what has `lvalue` in it, only loads what is there.
bool IsRead(const Expr *absl_nonnull lvalue, const Stmt *absl_nullable by) {
  if (const auto *cast = llvm::dyn_cast_or_null<clang::CastExpr>(by)) {
    return cast->getCastKind() == clang::CK_LValueToRValue;
  }
  if (const auto *assembly = llvm::dyn_cast_or_null<clang::AsmStmt>(by)) {
    return absl::c_none_of(
        llvm::make_range(assembly->begin_outputs(), assembly->end_outputs()),
        [&](const Expr *absl_nonnull one) {
          return one->IgnoreParens() == lvalue;
        });
  }
  return llvm::isa_and_nonnull<clang::UnaryExprOrTypeTraitExpr>(by);
}

// Whether `f` does no more with `at`, a pointer that it is given, than load
// what is there. That it points to a const does not say so: a cast takes that
// away.
bool OnlyLoads(const FuseFunction &f, const clang::ParmVarDecl &at) {
  // ParentMap takes no const, and changes nothing.
  clang::ParentMap parents(const_cast<Stmt *>(f.decl->getBody()));
  return absl::c_all_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    if (ref == nullptr || ref->getDecl() != &at || !parents.hasParent(s)) {
      return true;
    }
    const auto *there =
        llvm::dyn_cast_or_null<Expr>(parents.getParentIgnoreParenCasts(ref));
    const auto *through = llvm::dyn_cast_or_null<clang::UnaryOperator>(there);
    return there != nullptr &&
           (llvm::isa<clang::ArraySubscriptExpr>(there) ||
            (through != nullptr && through->getOpcode() == clang::UO_Deref)) &&
           IsRead(there, parents.getParentIgnoreParens(there));
  });
}

// The field that `address` is the address of; empty for none.
std::string NameOfAddressed(const Expr *absl_nonnull address) {
  const Expr *at = AddressedBy(address);
  return at == nullptr ? "" : NameOfLvalue(at);
}

// Whether `by`, what has `address` of a field in it, leaves the field as it is,
// or is a function of bits, which each pass that asks for one of kBits knows.
bool Forms::LeavesAsIs(const Expr *absl_nonnull address,
                       const Stmt *absl_nullable by) const {
  if (const auto *e = llvm::dyn_cast_or_null<clang::BinaryOperator>(by)) {
    return e->isComparisonOp();
  }
  if (const auto *declares = llvm::dyn_cast_or_null<clang::DeclStmt>(by)) {
    return declares->isSingleDecl() &&
           IsOfHeader(declares->getSingleDecl()->getLocation()) &&
           MacroAround(*declares, context_) == "smp_load_acquire";
  }
  const auto *call = llvm::dyn_cast_or_null<CallExpr>(by);
  const FunctionDecl *callee =
      call == nullptr ? nullptr : call->getDirectCallee();
  if (callee == nullptr) {
    return false;
  }
  if (std::optional<BitOp> op = BitOpOf(NameOf(callee)); op.has_value()) {
    return (op->asks && !op->to.has_value()) ||
           absl::c_linear_search(kBits, NameOfAddressed(address));
  }
  for (unsigned i = 0; i < callee->getNumParams(); ++i) {
    if (call->getArg(i)->IgnoreParenCasts() == address) {
      clang::QualType type = callee->getParamDecl(i)->getType();
      const FuseFunction *ours = fuse_.Ours(callee);
      return type->isPointerType() &&
             type->getPointeeType().isConstQualified() &&
             (ours == nullptr ||
              OnlyLoads(*ours, *ours->decl->getParamDecl(i)));
    }
  }
  return false;
}

// Whether what is done with `address`, one of a field, leaves the field as it
// is, also as `*&x`.
bool Forms::IsSeen(const Expr *absl_nonnull address) const {
  for (;;) {
    const Stmt *by = parents_.getParentIgnoreParenCasts(address);
    const auto *through = llvm::dyn_cast_or_null<clang::UnaryOperator>(by);
    if (through == nullptr || through->getOpcode() != clang::UO_Deref) {
      return LeavesAsIs(address, by);
    }
    const Stmt *use = parents_.getParentIgnoreParens(through);
    const auto *again = llvm::dyn_cast_or_null<clang::UnaryOperator>(use);
    if (again == nullptr || again->getOpcode() != clang::UO_AddrOf) {
      return IsRead(through, use);
    }
    address = again;
  }
}

// Whether `decl` is a variable that starts with `address`.
bool StartsWithAddress(const clang::Decl *absl_nonnull decl,
                       const Expr *absl_nonnull address) {
  const auto *var = llvm::dyn_cast<clang::VarDecl>(decl);
  return var != nullptr && var->hasInit() &&
         var->getInit()->IgnoreParenCasts() == address;
}

// Where the body names a variable that starts with `address`, but for what is
// in a type.
std::vector<const Expr *> Forms::UsesAfter(
    const Expr *absl_nonnull address) const {
  Statements all;
  // It takes no const, and changes nothing.
  all.TraverseStmt(const_cast<Stmt *>(body_));
  std::vector<const Expr *> uses;
  for (const Stmt *s : all.all) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    if (ref != nullptr && StartsWithAddress(ref->getDecl(), address) &&
        parents_.hasParent(ref)) {
      uses.push_back(ref);
    }
  }
  return uses;
}

// Whether each store at `address`, one of a field, is one that stores.h reads:
// at `*&x`, or at `*p` where `p` is a local that starts with the address, as
// the smp_store_release of an architecture has it. init_flags.cc reads those
// too.
bool Forms::IsStoreSeen(const Expr *absl_nonnull address) const {
  std::vector<const Expr *> left = {address};
  while (!left.empty()) {
    const Expr *one = left.back();
    left.pop_back();
    const Stmt *by = parents_.getParentIgnoreParenCasts(one);
    if (llvm::isa_and_nonnull<clang::DeclStmt>(by)) {
      absl::c_copy(UsesAfter(one), std::back_inserter(left));
      continue;
    }
    const auto *through = llvm::dyn_cast_or_null<clang::UnaryOperator>(by);
    if (through == nullptr || through->getOpcode() != clang::UO_Deref) {
      if (!LeavesAsIs(one, by)) {
        return false;
      }
      continue;
    }
    const Stmt *use = parents_.getParentIgnoreParens(through);
    const auto *again = llvm::dyn_cast_or_null<clang::UnaryOperator>(use);
    if (again != nullptr && again->getOpcode() == clang::UO_AddrOf) {
      left.push_back(again);
    } else if (!IsRead(through, use) && StoredBy(use).empty()) {
      return false;
    }
  }
  return true;
}

// `m`, or the element of it where it is an array that one is taken of by its
// index; null when that is no number and no pointer. What is done with an array
// by its name alone is not asked (row_gaps.txt, G23).
const Expr *absl_nullable Forms::ScalarOf(const MemberExpr &m) const {
  const Expr *at = &m;
  while (at->getType()->isArrayType()) {
    const auto *element = llvm::dyn_cast_or_null<clang::ArraySubscriptExpr>(
        parents_.getParentIgnoreParenCasts(at));
    if (element == nullptr) {
      return nullptr;
    }
    at = element;
  }
  return at->getType()->isScalarType() ? at : nullptr;
}

void Forms::CheckField(const MemberExpr &m) {
  const clang::FieldDecl *field = FieldOf(&m);
  const Expr *at = ScalarOf(m);
  if (at == nullptr ||
      (!IsOfFuse(field->getParent()) && fuse_.FileOf(field) != kMessages &&
       !absl::c_linear_search(kAsked, OwnerOf(field)))) {
    return;
  }
  // No body and no initialiser is a field as it is, so something is around it.
  const Stmt *by = parents_.getParentIgnoreParens(at);
  const auto *e = llvm::dyn_cast<clang::UnaryOperator>(by);
  if (e != nullptr && e->getOpcode() == clang::UO_AddrOf) {
    CheckAddress(*e, field);
  } else if (!IsRead(at, by) &&
             (llvm::isa<clang::AsmStmt>(by) || StoredBy(by).empty()) &&
             // No pass can ask for one of a struct that has no name, as the
             // get_user of an architecture makes one.
             !OwnerOf(field).empty()) {
    Refuse(*at, absl::StrCat("is ", NameOfField(field),
                             ", and is neither loaded nor stored by its name"));
  }
}

void Forms::CheckAddress(const clang::UnaryOperator &e,
                         const clang::FieldDecl *absl_nonnull field) {
  std::string name = NameOfField(field);
  bool is_known =
      absl::c_linear_search(kAddressed, name)
          ? !absl::c_linear_search(kStoresSeen, name) || IsStoreSeen(&e)
          : absl::c_linear_search(kAddressed, absl::StrCat(name, " in ", by_));
  if (!is_known && !IsSeen(&e)) {
    Refuse(e, absl::StrCat("is the address of ", name,
                           ", and goes where a store to it has no name"));
  }
}

void Forms::CheckCall(const CallExpr &call) {
  if (const FunctionDecl *callee = call.getDirectCallee()) {
    std::string_view name = NameOf(callee);
    bool clears =
        IsMemsetName(name) && ConstantOf(call.getArg(1), context_) == 0;
    if ((IsMemsetName(name) || IsByteCopyName(name)) && !clears &&
        absl::c_any_of(call.arguments(), [&](const Expr *absl_nonnull one) {
          clang::QualType type = one->IgnoreParenCasts()->getType();
          return type->isPointerType() && IsByField(type->getPointeeType());
        })) {
      Refuse(call, "copies or fills a struct by its bytes");
    }
    return;
  }
  const Expr *by = call.getCallee()->IgnoreParenCasts();
  while (const auto *e = llvm::dyn_cast<clang::UnaryOperator>(by)) {
    by = e->getSubExpr()->IgnoreParenCasts();
  }
  const MemberExpr *m = MemberOf(by);
  const clang::VarDecl *in = m == nullptr ? nullptr : VariableAround(m);
  // A tracepoint runs who is hooked to it.
  if (!IsOfHeader(call.getCallee()->getExprLoc()) &&
      (m == nullptr || (in != nullptr && in->hasLocalStorage()))) {
    Refuse(call,
           "is a call by a pointer that is in no field, or in a variable");
  } else if (m != nullptr) {
    CheckGiven(call, *m);
  }
}

void Forms::CheckGiven(const CallExpr &call, const MemberExpr &by) {
  std::string field = NameOfField(FieldOf(&by));
  if (given_.contains(field) && !absl::c_linear_search(kFollowed, field)) {
    Refuse(call,
           absl::StrCat("is a call of what a function stored in ", field));
  }
}

void Forms::CheckWhole(const Expr &e) {
  const auto *cast = llvm::dyn_cast<clang::CastExpr>(&e);
  if (llvm::isa<InitListExpr>(e) && !IsZero(&e, context_)) {
    Refuse(e, "fills a struct at once");
  } else if (cast != nullptr && !llvm::isa<clang::CompoundLiteralExpr>(
                                    cast->getSubExpr()->IgnoreParens())) {
    Refuse(e, "copies a struct at once");
  }
}

void Forms::Check(const Stmt *absl_nonnull s) {
  // What is in a type, as in typeof, is not run.
  if (s != body_ && !parents_.hasParent(s)) {
    return;
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
    CheckCall(*call);
  } else if (const auto *m = llvm::dyn_cast<MemberExpr>(s)) {
    CheckField(*m);
  } else if (const auto *whole = llvm::dyn_cast<Expr>(s);
             whole != nullptr && IsByField(whole->getType())) {
    CheckWhole(*whole);
  }
}

}  // namespace

std::span<const std::string_view> FieldsStoredUnseen() { return kAddressed; }
std::span<const std::string_view> FieldsOfBits() { return kBits; }

std::vector<std::string> UnseenForms(std::string_view kernel,
                                     std::span<clang::ASTContext *const> units,
                                     std::string_view root) {
  FuseProgram fuse(units, root);
  absl::btree_set<std::string> rows;
  auto add = [&](std::string_view where, const Forms &forms) {
    for (const std::string &why : forms.found()) {
      rows.insert(absl::StrCat(
          kernel, " ", where, " not derived: what it stores and calls: ", why));
    }
  };
  absl::btree_set<std::string> given;
  for (const auto &f : fuse.functions()) {
    for (const Stmt *s : f->stmts) {
      absl::c_move(GivenFunctions(s), std::inserter(given, given.end()));
    }
  }
  for (const auto &f : fuse.functions()) {
    Forms forms(fuse, given, *f->decl, f->decl->getBody());
    absl::c_for_each(f->stmts,
                     [&](const Stmt *absl_nonnull s) { forms.Check(s); });
    add(f->where, forms);
  }
  for (const clang::VarDecl *absl_nonnull var : fuse.variables()) {
    std::string file = fuse.FileOf(var);
    const Expr *init = var->getInit();
    if (init == nullptr || !absl::StartsWith(file, kFuse)) {
      continue;
    }
    Statements statements;
    statements.TraverseStmt(init);
    Forms forms(fuse, given, *var, init);
    absl::c_for_each(statements.all,
                     [&](const Stmt *absl_nonnull s) { forms.Check(s); });
    add(absl::StrCat(file, ":", std::string_view(var->getName())), forms);
  }
  return {rows.begin(), rows.end()};
}

}  // namespace dcfs

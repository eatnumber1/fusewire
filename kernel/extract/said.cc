// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/said.h"

#include <array>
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
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "bedrock/status.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::Expr;
using clang::Stmt;
using clang::VarDecl;

constexpr std::string_view kHeader = "include/uapi/linux/fuse.h";
// Where the daemon reads, writes and asks of /dev/fuse.
constexpr std::string_view kDevice = "fs/fuse/dev.c:";
// The structs of that header whose names do not say who writes them, as `_in`
// does of the kernel but for an ioctl's, and `_out` of the daemon; and whether
// the daemon writes one.
struct Record {
  std::string_view name;
  bool is_said;
};
constexpr auto kRecords = std::to_array<Record>({
    {.name = "fuse_attr", .is_said = true},
    {.name = "fuse_backing_create_in", .is_said = true},  // an ioctl's
    {.name = "fuse_backing_map", .is_said = true},        // an ioctl's
    {.name = "fuse_dirent", .is_said = true},
    {.name = "fuse_direntplus", .is_said = true},
    {.name = "fuse_ext_header", .is_said = false},
    {.name = "fuse_extent", .is_said = true},
    {.name = "fuse_file_lock", .is_said = true},
    {.name = "fuse_forget_one", .is_said = false},
    {.name = "fuse_in_header", .is_said = false},
    {.name = "fuse_ioctl_iovec", .is_said = true},
    {.name = "fuse_kstatfs", .is_said = true},
    {.name = "fuse_out_header", .is_said = true},
    {.name = "fuse_removemapping_one", .is_said = false},
    {.name = "fuse_secctx", .is_said = false},
    {.name = "fuse_secctx_header", .is_said = false},
    {.name = "fuse_statx", .is_said = true},
    {.name = "fuse_supp_groups", .is_said = false},
    {.name = "fuse_sx_time", .is_said = true},
    {.name = "fuse_uring_cmd_req", .is_said = true},
    {.name = "fuse_uring_req_header", .is_said = true},
});
// Whether the daemon writes the struct `name` of the header; none when neither
// its name nor the list says.
std::optional<bool> IsWritten(std::string_view name) {
  const auto *listed = absl::c_find_if(
      kRecords, [&](const Record &each) { return each.name == name; });
  if (listed != kRecords.end()) {
    return listed->is_said;
  }
  if (absl::EndsWith(name, "_out")) {
    return true;
  }
  return absl::EndsWith(name, "_in") ? std::optional(false) : std::nullopt;
}

// The struct that copy_from_user, or another of uaccess.h that copies in to its
// first argument, makes of the user's memory by `s`; null for anything else.
const clang::RecordDecl *absl_nullable CopiedIn(const Stmt *absl_nonnull s) {
  const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
  const clang::FunctionDecl *callee = CalleeOf(s);
  if (callee == nullptr || call->getNumArgs() == 0 ||
      !absl::StrContains(NameOf(callee), "copy_") ||
      !absl::StrContains(NameOf(callee), "from_user")) {
    return nullptr;
  }
  return call->getArg(0)
      ->IgnoreParenCasts()
      ->getType()
      ->getPointeeOrArrayElementType()
      ->getAsRecordDecl();
}

// memdup_user, or that of its kin (include/linux/string.h) that `s` calls: they
// give the user's memory as a `void *`, which says of no struct. Empty for
// anything else.
std::string_view GivesACopy(const Stmt *absl_nonnull s) {
  const clang::FunctionDecl *callee = CalleeOf(s);
  std::string_view name = callee == nullptr ? "" : NameOf(callee);
  return absl::StrContains(name, "dup") && absl::StrContains(name, "user")
             ? name
             : "";
}

// Which function copies a struct of the header in that is not in `said`, and
// which struct, or that this is not read; empty for none.
std::string CopiedInUnsaid(const FuseProgram &program,
                           const absl::flat_hash_set<std::string> &said) {
  for (const auto &f : program.functions()) {
    for (const Stmt *s : f->stmts) {
      const clang::RecordDecl *record = CopiedIn(s);
      if (record != nullptr && program.FileOf(record) == kHeader &&
          !said.contains(record->getName())) {
        return absl::StrCat(f->where, " copies a struct ",
                            record->getName().str(),
                            " in. Say it in kRecords (said.cc)");
      }
      if (std::string_view name = GivesACopy(s); !name.empty()) {
        return absl::StrCat(
            f->where, " copies what ", name,
            " gives, and of which struct is not read (said.cc)");
      }
    }
  }
  return "";
}

// The expression that the value of `e` is, past parentheses, casts, a statement
// in an expression, as READ_ONCE is, a comma, whose value is its right side,
// and an address that is read at once.
const Expr *absl_nonnull Bare(const Expr *absl_nonnull e) {
  for (;;) {
    e = e->IgnoreParenCasts();
    const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(e);
    const auto *comma = llvm::dyn_cast<clang::BinaryOperator>(e);
    if (const auto *block = llvm::dyn_cast<clang::StmtExpr>(e)) {
      const auto *last =
          llvm::dyn_cast_or_null<Expr>(block->getSubStmt()->body_back());
      if (last == nullptr) {
        return e;
      }
      e = last;
    } else if (comma != nullptr && comma->getOpcode() == clang::BO_Comma) {
      // C11 6.5.17p2: the value of a comma is the value of its right side.
      e = comma->getRHS();
    } else if (unary != nullptr && unary->getOpcode() == clang::UO_Deref) {
      const auto *address = llvm::dyn_cast<clang::UnaryOperator>(
          unary->getSubExpr()->IgnoreParenCasts());
      if (address == nullptr || address->getOpcode() != clang::UO_AddrOf) {
        return e;
      }
      e = address->getSubExpr();
    } else {
      return e;
    }
  }
}

// The field that a store to `target` is of: of a member, or of what a local
// that was made with its address points to, as in cmpxchg; null for no field.
const clang::FieldDecl *absl_nullable FieldAt(const Expr *absl_nonnull target) {
  const Expr *bare = Bare(target);
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(bare);
  if (unary != nullptr && unary->getOpcode() == clang::UO_Deref) {
    const VarDecl *pointer = NamedVariable(unary->getSubExpr());
    const auto *address = pointer == nullptr || pointer->getInit() == nullptr
                              ? nullptr
                              : llvm::dyn_cast<clang::UnaryOperator>(
                                    pointer->getInit()->IgnoreParenCasts());
    if (address == nullptr || address->getOpcode() != clang::UO_AddrOf) {
      return nullptr;
    }
    bare = Bare(address->getSubExpr());
  }
  const auto *member = llvm::dyn_cast<clang::MemberExpr>(bare);
  return member == nullptr ? nullptr : FieldOf(member);
}

// The fields that `s` itself stores in.
std::vector<const clang::FieldDecl *> StoredBy(const Stmt *absl_nonnull s) {
  std::vector<const clang::FieldDecl *> fields;
  auto add = [&](const Expr *absl_nonnull target) {
    if (const clang::FieldDecl *field = FieldAt(target)) {
      fields.push_back(field);
    }
  };
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s);
  if (assign != nullptr && assign->isAssignmentOp()) {
    add(assign->getLHS());
  } else if (unary != nullptr && unary->isIncrementDecrementOp()) {
    add(unary->getSubExpr());
  } else if (const auto *assembly = llvm::dyn_cast<clang::GCCAsmStmt>(s)) {
    for (const Expr *output : assembly->outputs()) {
      add(output);
    }
  }
  return fields;
}

std::string NameOfField(const clang::FieldDecl *absl_nonnull field) {
  return absl::StrCat(OwnerOf(field), ".", std::string_view(field->getName()));
}

// Whether `callee` gives an open file for its number: what that is of is the
// daemon's, as the number.
bool GivesAFile(const clang::FunctionDecl *absl_nullable callee) {
  if (callee == nullptr) {
    return false;
  }
  const clang::RecordDecl *record = RecordOf(callee->getReturnType());
  return record != nullptr && record->getName() == "file";
}

// Whether `callee` gives memory of the size it is asked for, which is no answer
// to who has a number.
bool GivesNewMemory(const clang::FunctionDecl *absl_nullable callee) {
  return callee != nullptr && (callee->hasAttr<clang::AllocSizeAttr>() ||
                               callee->hasAttr<clang::RestrictAttr>());
}

bool IsTheError(const clang::FieldDecl *absl_nonnull field) {
  return OwnerOf(field) == "fuse_out_header" && field->getName() == "error";
}

// Whether `e` is the error of a header that a function has just read, and gives
// to another: that is the code of a notification.
bool IsNotifyCode(const Expr *absl_nonnull e) {
  const auto *member = llvm::dyn_cast<clang::MemberExpr>(Bare(e));
  return member != nullptr && !member->isArrow() &&
         IsTheError(FieldOf(member)) &&
         NamedVariable(member->getBase()) != nullptr;
}

// The field that `s` is an exchange of: xchg, cmpxchg and their like declare a
// pointer to it (include/linux/atomic/atomic-instrumented.h), and then do what
// each architecture does, by assembly or by a function; null for none.
const clang::FieldDecl *absl_nullable ExchangedBy(const Stmt *absl_nonnull s,
                                                  const ASTContext &context) {
  const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s);
  const auto *pointer =
      declared == nullptr || !declared->isSingleDecl()
          ? nullptr
          : llvm::dyn_cast<VarDecl>(declared->getSingleDecl());
  if (pointer == nullptr || pointer->getName() != "__ai_ptr" ||
      !pointer->hasInit() ||
      !absl::StrContains(MacroAround(*s, context), "xchg")) {
    return nullptr;
  }
  const auto *address = llvm::dyn_cast<clang::UnaryOperator>(
      pointer->getInit()->IgnoreParenCasts());
  return address == nullptr || address->getOpcode() != clang::UO_AddrOf
             ? nullptr
             : FieldAt(address->getSubExpr());
}

// Whether `s` stores a number that is always the same, or counts by one: what
// it stores in says that it was run. A pointer, a time or a version is what it
// is by itself, also when it is stored by assembly, as smp_store_release of
// some architectures does. An exchange counts too: a pointer is there from then
// on.
bool SaysItRan(const Stmt *absl_nonnull s, const clang::FieldDecl &field,
               const ASTContext &context) {
  if (llvm::isa<clang::GCCAsmStmt>(s)) {
    return !field.getType()->isPointerType();
  }
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
  return assign == nullptr || (!assign->getRHS()->getType()->isPointerType() &&
                               assign->getRHS()->isEvaluatable(context));
}

// Whether `field` is of an object that the VFS keeps between requests, which
// has what fs/fuse stores in it: other code changes it too, as an unlink does
// the inode's i_nlink, so what is there may be the daemon's.
bool IsOfTheVfs(const clang::FieldDecl *absl_nonnull field) {
  std::string_view owner = OwnerOf(field);
  return owner == "inode" || owner == "super_block" || owner == "dentry";
}

}  // namespace

Said::Said(const FuseProgram &program, absl::flat_hash_set<std::string> records,
           ErrorNames errors)
    : program_(program),
      records_(std::move(records)),
      errors_(std::move(errors)),
      paths_(program, errors_) {
  absl::flat_hash_set<const FuseFunction *> handed;
  for (const auto &f : program_.functions()) {
    NoteCalls(f->stmts, f.get(), handed);
    for (const Stmt *s : f->stmts) {
      NoteLocals(*s);
    }
  }
  for (const VarDecl *table : program_.variables()) {
    if (table->hasInit()) {
      Statements parts;
      parts.TraverseStmt(table->getInit());
      NoteCalls(parts.all, nullptr, handed);
    }
  }
  for (const FuseFunction *f : handed) {
    calls_.erase(f);
  }
  while (Grow()) {
  }
}

// Notes what `stmts`, of `by` or of no function, call; and adds to `handed` the
// functions that they name otherwise: who has one may call it at any time.
void Said::NoteCalls(const std::vector<const Stmt *> &stmts,
                     const FuseFunction *absl_nullable by,
                     absl::flat_hash_set<const FuseFunction *> &handed) {
  absl::flat_hash_set<const Stmt *> called;
  const FuseFunction *caller = by;
  for (const Stmt *s : stmts) {
    const FuseFunction *callee = program_.Ours(CalleeOf(s));
    if (callee != nullptr && caller != nullptr) {
      calls_[callee].push_back({.at = s, .by = caller});
      called.insert(
          llvm::cast<clang::CallExpr>(s)->getCallee()->IgnoreParenCasts());
    }
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    const FuseFunction *named =
        ref == nullptr ? nullptr
                       : program_.Ours(llvm::dyn_cast<clang::FunctionDecl>(
                             ref->getDecl()));
    if (named != nullptr && !called.contains(ref)) {
      handed.insert(named);
    }
  }
}

// Notes the structs of fs/fuse that a function has a variable of.
void Said::NoteLocals(const Stmt &s) {
  const auto *declared = llvm::dyn_cast<clang::DeclStmt>(&s);
  if (declared == nullptr) {
    return;
  }
  for (const clang::Decl *decl : declared->decls()) {
    const auto *var = llvm::dyn_cast<VarDecl>(decl);
    const clang::RecordDecl *record =
        var == nullptr ? nullptr : var->getType()->getAsRecordDecl();
    if (record != nullptr && !record->getName().empty() &&
        absl::StartsWith(program_.FileOf(record), "fs/fuse/")) {
      own_.insert(record->getName().str());
    }
  }
}

std::vector<Paths::Side> Said::Around(const Stmt *absl_nonnull branch,
                                      const Expr *absl_nonnull asks,
                                      const FuseFunction &f, bool past) {
  std::vector<Paths::Side> around = PathsOf(f).Around(branch, asks, past);
  std::erase_if(
      around, [&](const Paths::Side &each) { return !Has(each.condition, f); });
  return around;
}

absl::btree_set<std::string> Said::KeptIn(const Expr *absl_nonnull e) const {
  Statements parts;
  parts.TraverseStmt(e);
  absl::btree_set<std::string> kept;
  for (const Stmt *s : parts.all) {
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
    if (member != nullptr && kept_.contains(NameOfField(FieldOf(member)))) {
      kept.insert(NameOfField(FieldOf(member)));
    }
  }
  return kept;
}

// Whether `condition` tells of what the daemon wrote.
bool Said::Tells(const Expr *absl_nonnull condition,
                 const FuseFunction &f) const {
  return Look(condition, f, /*for_flow=*/true) || AsksWhatIsFound(condition, f);
}

bool Said::IsUnder(const Stmt *absl_nonnull s, const FuseFunction &f) {
  if (under_.contains(&f)) {
    return true;
  }
  auto [it, added] = deciding_.try_emplace(s);
  if (added) {
    it->second = PathsOf(f).Deciding(s);
  }
  return absl::c_any_of(it->second, [&](const Expr *absl_nonnull each) {
    return Tells(each, f);
  });
}

bool Said::UnderAll(const Stmt *absl_nonnull s, const FuseFunction &f) {
  return absl::c_any_of(
      PathsOf(f).DecidingAll(s),
      [&](const Expr *absl_nonnull each) { return Tells(each, f); });
}

// Whether `pointer` is one that a function gave for a value that the daemon
// wrote, or that is kept.
bool Said::IsFound(const Expr *absl_nonnull pointer,
                   const FuseFunction &f) const {
  const Expr *bare = Bare(pointer);
  if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(bare)) {
    return kept_.contains(NameOfField(FieldOf(member)));
  }
  if (const VarDecl *var = NamedVariable(bare)) {
    return found_.contains(var);
  }
  const auto *call = llvm::dyn_cast<clang::CallExpr>(bare);
  if (call == nullptr) {
    return false;
  }
  if (const FuseFunction *ours = program_.Ours(CalleeOf(call))) {
    return finds_.contains(ours);
  }
  return !GivesNewMemory(CalleeOf(call)) &&
         absl::c_any_of(call->arguments(),
                        [&](const Expr *absl_nonnull argument) {
                          return Look(argument, f, /*for_flow=*/true);
                        });
}

// Whether `e` asks whether there is such a pointer, or which one it is.
bool Said::AsksWhatIsFound(const Expr *absl_nonnull e,
                           const FuseFunction &f) const {
  std::vector<const Expr *> work = {e};
  while (!work.empty()) {
    const Expr *bare = work.back()->IgnoreParenCasts();
    work.pop_back();
    const auto *both = llvm::dyn_cast<clang::BinaryOperator>(bare);
    const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(bare);
    if (bare->getType()->isPointerType()) {
      if (IsFound(bare, f)) {
        return true;
      }
    } else if (both != nullptr &&
               (both->isLogicalOp() || both->isEqualityOp())) {
      work.insert(work.end(), {both->getLHS(), both->getRHS()});
    } else if (unary != nullptr && unary->getOpcode() == clang::UO_LNot) {
      work.push_back(unary->getSubExpr());
    }
  }
  return false;
}

// Whether `s` is run only where something is the same as a value that the
// daemon wrote, as the number of the request that a list is searched for.
bool Said::IsForItsNumber(const Stmt *absl_nonnull s, const FuseFunction &f) {
  return absl::c_any_of(
      PathsOf(f).Deciding(s), [&](const Expr *absl_nonnull each) {
        const auto *same =
            llvm::dyn_cast<clang::BinaryOperator>(each->IgnoreParenCasts());
        return same != nullptr && same->getOpcode() == clang::BO_EQ &&
               Look(same, f, /*for_flow=*/true);
      });
}

// Notes the pointer that `s` gives a local, or returns, when it is found.
bool Said::Find(const Stmt *absl_nonnull s, const FuseFunction &f) {
  auto give = [&](const VarDecl *absl_nullable to,
                  const Expr *absl_nullable value) {
    const Expr *given = value;
    return to != nullptr && given != nullptr &&
           to->getType()->isPointerType() && !MayCarry(to->getType()) &&
           !found_.contains(to) && IsFound(given, f) &&
           found_.insert(to).second;
  };
  bool grew = false;
  if (const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s)) {
    return assign->getOpcode() == clang::BO_Assign &&
           give(NamedVariable(assign->getLHS()), assign->getRHS());
  }
  if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s)) {
    for (const clang::Decl *decl : declared->decls()) {
      const auto *var = llvm::dyn_cast<VarDecl>(decl);
      grew |= var != nullptr && give(var, var->getInit());
    }
    return grew;
  }
  const auto *end = llvm::dyn_cast<clang::ReturnStmt>(s);
  const Expr *value = end == nullptr ? nullptr : end->getRetValue();
  return value != nullptr && f.decl->getReturnType()->isPointerType() &&
         !MayCarry(f.decl->getReturnType()) && !finds_.contains(&f) &&
         (IsFound(value, f) || IsForItsNumber(s, f)) &&
         finds_.insert(&f).second;
}

// Whether an object of `record` is made for one request, or for less: some
// function has one of its own, or it has such an object in it. What is kept in
// it is not kept for the next.
bool Said::IsOfOneRequest(const clang::RecordDecl *absl_nonnull record) const {
  std::vector<const clang::RecordDecl *> work = {record};
  while (!work.empty()) {
    const clang::RecordDecl *each = work.back();
    work.pop_back();
    if (own_.contains(each->getName().str())) {
      return true;
    }
    for (const clang::FieldDecl *field : each->fields()) {
      if (const clang::RecordDecl *in = field->getType()->getAsRecordDecl()) {
        work.push_back(in);
      }
    }
  }
  return false;
}

// Notes the fields of fs/fuse's own, or of the VFS's, that `s` stores what the
// daemon wrote in, and those of its own where it stores anything because a
// condition on that says so.
bool Said::Keep(const Stmt *absl_nonnull s, const FuseFunction &f) {
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
  bool grew = false;
  const ASTContext &context = f.decl->getASTContext();
  std::vector<const clang::FieldDecl *> stored = StoredBy(s);
  if (const clang::FieldDecl *exchanged = ExchangedBy(s, context)) {
    stored.push_back(exchanged);
  }
  for (const clang::FieldDecl *field : stored) {
    std::string name = NameOfField(field);
    bool own = absl::StartsWith(program_.FileOf(field), "fs/fuse/");
    if (records_.contains(std::string(OwnerOf(field))) ||
        kept_.contains(name) || (!own && !IsOfTheVfs(field)) ||
        absl::EndsWith(program_.FileOf(field), "/fuse_trace.h")) {
      continue;
    }
    bool says = assign != nullptr && MayCarry(field->getType()) &&
                Look(assign->getRHS(), f, /*for_flow=*/true);
    // A flag stored past a check of what the daemon wrote, as inode.c's
    // rootmode_present and dev_uring.c's io_uring: the other side of the check
    // refuses, and the flag still says that the check passed.
    bool ran = own && SaysItRan(s, *field, context) &&
               !IsOfOneRequest(field->getParent());
    if (says || (ran && (IsUnder(s, f) || UnderAll(s, f)))) {
      kept_.insert(std::move(name));
      grew = true;
    }
  }
  return grew;
}

// Notes the functions that are called only where a condition says so.
bool Said::NoteCallees() {
  bool grew = false;
  for (const auto &[callee, calls] : calls_) {
    if (!under_.contains(callee) &&
        absl::c_all_of(calls, [&](const Call &call) {
          return call.by != callee && IsUnder(call.at, *call.by);
        })) {
      under_.insert(callee);
      grew = true;
    }
  }
  return grew;
}

absl::StatusOr<absl::flat_hash_set<std::string>> SaidRecords(
    std::string_view kernel, std::span<ASTContext *const> units,
    const FuseProgram &program) {
  absl::flat_hash_set<std::string> said;
  for (const ASTContext *unit : units) {
    for (const clang::Decl *decl : unit->getTranslationUnitDecl()->decls()) {
      const auto *record = llvm::dyn_cast<clang::RecordDecl>(decl);
      if (record == nullptr || program.FileOf(record) != kHeader) {
        continue;
      }
      std::string name = record->getName().str();
      std::optional<bool> written = IsWritten(name);
      if (!written.has_value()) {
        return FailedPreconditionErrorBuilder()
               << kernel << ": who writes a struct " << name
               << "? Say it in kRecords (said.cc)";
      }
      if (*written) {
        said.insert(std::move(name));
      }
    }
  }
  if (std::string unlisted = CopiedInUnsaid(program, said); !unlisted.empty()) {
    return FailedPreconditionErrorBuilder() << kernel << ": " << unlisted;
  }
  return said;
}

// Adds to `work` the parts of `s` that its value is made of. A call's are its
// arguments; but a pointer it returns is made only of pointers to bytes, as
// memchr's: an inode that is found by a node id is the kernel's own.
void Said::AddParts(const Stmt *absl_nonnull s,
                    std::vector<const Stmt *> &work) const {
  if (llvm::isa<clang::UnaryExprOrTypeTraitExpr>(s)) {
    return;  // it is not evaluated
  }
  if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
      member != nullptr && member->isArrow()) {
    // What a pointer that is kept points to is not kept for that.
    const auto *base =
        llvm::dyn_cast<clang::MemberExpr>(Bare(member->getBase()));
    if (base != nullptr && !MayCarry(base->getType())) {
      return;
    }
  }
  const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
  if (call == nullptr) {
    absl::c_copy_if(
        s->children(), std::back_inserter(work),
        [](const Stmt *absl_nullable part) { return part != nullptr; });
    return;
  }
  for (const Expr *argument : call->arguments()) {
    clang::QualType type = argument->IgnoreParenImpCasts()->getType();
    bool bytes = type->isPointerType() &&
                 (type->getPointeeType()->isAnyCharacterType() ||
                  type->getPointeeType()->isVoidType() || IsSaidRecord(type));
    if (!call->getType()->isPointerType() || bytes || type->isArrayType()) {
      work.push_back(argument);
    }
  }
}

// Whether `s` by itself is said, or is not whatever its parts are; none where
// they say it. `for_flow`: whether it is asked for a value that is handed on.
// An error the daemon answered is not followed: what a function does with one
// is its own caller's business, and near every `if (err)` would be a row.
std::optional<bool> Said::IsSaid(const Stmt *absl_nonnull s,
                                 const FuseFunction &f, bool for_flow) const {
  if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(s)) {
    const clang::FieldDecl *field = FieldOf(member);
    if (!records_.contains(std::string(OwnerOf(field)))) {
      return MayCarry(member->getType()) && kept_.contains(NameOfField(field))
                 ? std::optional(true)
                 : std::nullopt;
    }
    return !for_flow || !IsTheError(field);
  }
  if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s)) {
    const auto *var = llvm::dyn_cast<VarDecl>(ref->getDecl());
    return var != nullptr &&
           (variables_.contains(var) || IsSaidRecord(var->getType()));
  }
  return CalleeOf(s) == nullptr ? std::nullopt
                                : IsGiven(*llvm::cast<clang::CallExpr>(s), f);
}

// The same of what `call`, of a function by its name, returns.
std::optional<bool> Said::IsGiven(const clang::CallExpr &call,
                                  const FuseFunction &f) const {
  const clang::FunctionDecl *callee = CalleeOf(&call);
  if (const FuseFunction *ours = program_.Ours(callee)) {
    return results_.contains(ours);
  }
  if (NameOf(callee) == "PTR_ERR" &&
      fails_.contains(program_.Ours(CalleeOf(Bare(call.getArg(0)))))) {
    return true;
  }
  // How long what the daemon writes to /dev/fuse is.
  return NameOf(callee) == "iov_iter_count" &&
                 absl::StartsWith(f.where, kDevice)
             ? std::optional(true)
             : std::nullopt;
}

bool Said::Look(const Expr *absl_nonnull e, const FuseFunction &f,
                bool for_flow) const {
  std::vector<const Stmt *> work = {e};
  while (!work.empty()) {
    const Stmt *s = work.back();
    work.pop_back();
    std::optional<bool> said = IsSaid(s, f, for_flow);
    if (!said.has_value()) {
      AddParts(s, work);
    } else if (*said) {
      return true;
    }
  }
  return false;
}

// Whether a value of `type` may be the daemon's: not a pointer to a struct of
// the kernel's own, by whatever it was found.
bool Said::MayCarry(clang::QualType type) const {
  return !type->isPointerType() || RecordOf(type) == nullptr ||
         IsSaidRecord(type);
}

// Notes that `to` is given `value`; whether it was not known to be said.
bool Said::Give(const VarDecl *absl_nullable to,
                const Expr *absl_nullable value, const FuseFunction &f) {
  if (to == nullptr || value == nullptr || variables_.contains(to)) {
    return false;
  }
  const Expr *given = value;
  if (GivesAFile(CalleeOf(Bare(given))) && IsFound(given, f)) {
    return variables_.insert(to).second;
  }
  return MayCarry(to->getType()) && Look(given, f, /*for_flow=*/true) &&
         variables_.insert(to).second;
}

// Whether `value`, which `f` returns, is an error as a pointer, and that error
// is said.
bool Said::GivesError(const Expr *absl_nonnull value,
                      const FuseFunction &f) const {
  const clang::FunctionDecl *callee = CalleeOf(Bare(value));
  if (callee == nullptr) {
    return false;
  }
  const Expr *error = NameOf(callee) == "ERR_PTR"
                          ? llvm::cast<clang::CallExpr>(Bare(value))->getArg(0)
                          : nullptr;
  return fails_.contains(program_.Ours(callee)) ||
         (error != nullptr && Look(error, f, /*for_flow=*/true));
}

// The same of what `s` stores in variables, gives parameters, or returns.
bool Said::GiveBy(const Stmt *absl_nonnull s, const FuseFunction &f) {
  bool grew = false;
  if (const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s)) {
    return assign->isAssignmentOp() &&
           Give(NamedVariable(assign->getLHS()), assign->getRHS(), f);
  }
  if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s)) {
    for (const clang::Decl *decl : declared->decls()) {
      const auto *var = llvm::dyn_cast<VarDecl>(decl);
      grew |= var != nullptr && Give(var, var->getInit(), f);
    }
    return grew;
  }
  if (const auto *end = llvm::dyn_cast<clang::ReturnStmt>(s)) {
    const Expr *value = end->getRetValue();
    if (value != nullptr && GivesError(value, f)) {
      return fails_.insert(&f).second;
    }
    if (value == nullptr || results_.contains(&f) ||
        !MayCarry(f.decl->getReturnType()) ||
        !Look(value, f, /*for_flow=*/true)) {
      return false;
    }
    results_.insert(&f);
    return true;
  }
  return GiveNumber(s, f) || GiveCallee(s, f);
}

// Notes the number that `s` reads of an ioctl on /dev/fuse, as get_user does.
bool Said::GiveNumber(const Stmt *absl_nonnull s, const FuseFunction &f) {
  const auto *assembly = llvm::dyn_cast<clang::GCCAsmStmt>(s);
  if (assembly == nullptr || !absl::StartsWith(f.where, kDevice) ||
      !IsOfGetUser(*assembly, f.decl->getASTContext())) {
    return false;
  }
  bool grew = false;
  for (const Expr *output : assembly->outputs()) {
    const VarDecl *var = NamedVariable(output);
    grew |= var != nullptr && variables_.insert(var).second;
  }
  return grew;
}

// Notes the parameters that `s`, a call, gives such a value.
bool Said::GiveCallee(const Stmt *absl_nonnull s, const FuseFunction &f) {
  const FuseFunction *callee = program_.Ours(CalleeOf(s));
  if (callee == nullptr) {
    return false;
  }
  bool grew = false;
  const auto *call = llvm::cast<clang::CallExpr>(s);
  for (const clang::ParmVarDecl *param : callee->decl->parameters()) {
    const Expr *given = call->getArg(param->getFunctionScopeIndex());
    grew |= Give(param, given, f) ||
            (IsNotifyCode(given) && variables_.insert(param).second);
  }
  return grew;
}

bool Said::Grow() {
  bool grew = false;
  for (const auto &f : program_.functions()) {
    for (const Stmt *s : f->stmts) {
      grew |= GiveBy(s, *f);
      grew |= Find(s, *f);
      grew |= Keep(s, *f);
    }
  }
  return NoteCallees() || grew;
}

}  // namespace dcfs

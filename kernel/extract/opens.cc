// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/opens.h"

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
#include "absl/functional/function_ref.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/counted_code.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/reply_runner.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"

// What is taken for granted of the kernel, and of no function of fs/fuse:
// - the VFS calls `release` once for a file whose `open` returned 0, or whose
//   finish_open did, and for no other. That FMODE_OPENED is in the mode of the
//   latter alone is derived (opened_files.h). One that finish_open opened and
//   then fails, an O_DIRECT open of a file with no direct_IO, is none of
//   fs/fuse's: references.h refuses such a file;
// - nobody else stores in a struct fuse_file, or in a file's private_data;
// - what reply_runner.cc does.
// That the last reference to a struct fuse_file sends what was made of it by
// then, and only once, is not: references.h shows it, and the `counted` rows
// have it.

namespace dcfs {
namespace {

using clang::BinaryOperator;
using clang::CallExpr;
using clang::Expr;
using clang::Stmt;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

// ---- What a base is (PathBase::field) ----

// A struct fuse_file:
constexpr std::string_view kOpenFile = "no error, an open file";
// The struct file that is released, or that the open file was put in:
constexpr std::string_view kFile = "a file";
// The one that is to be opened, before that:
constexpr std::string_view kGivenFile = "the file that is opened";

// ---- What a path did ----

// It put the open file in a struct file, which nobody has yet:
constexpr std::string_view kInFile = "file";
// finish_open left FMODE_OPENED in one:
constexpr std::string_view kOpened = "opened";
// The VFS has that one, and will release it:
constexpr std::string_view kKept = "+file";
constexpr std::string_view kTwice = "it is done twice with one open file";

// ---- The functions ----

// Whether `s` drops a reference to a struct fuse_file.
bool Drops(const Stmt *absl_nonnull s) {
  const auto *call = llvm::dyn_cast<CallExpr>(s);
  const clang::FunctionDecl *callee = CalleeOf(s);
  if (call == nullptr || callee == nullptr ||
      NameOf(callee) != "refcount_dec_and_test") {
    return false;
  }
  const clang::MemberExpr *count = CountIn(call);
  return count != nullptr && NameOfField(FieldOf(count)) == "fuse_file.count";
}

bool AsksToOpen(const FuseFunction &f) {
  return absl::c_any_of(f.stmts, [](const Stmt *absl_nonnull s) {
    return AskedBy(s) == "fuse_open_out";
  });
}

// Whether `f` itself has to do with an open file from its reply to its RELEASE.
bool OpensItself(const FuseFunction &f) {
  return AsksToOpen(f) ||
         absl::c_any_of(f.stmts, [](const Stmt *absl_nonnull s) {
           std::string name = NameStoredIn(s);
           const clang::FunctionDecl *callee = CalleeOf(s);
           return name == "fuse_file.fm" || name == "fuse_file.fh" ||
                  name == "file.private_data" || name == "fuse_release_in.fh" ||
                  Drops(s) ||
                  (callee != nullptr && NameOf(callee) == "finish_open");
         });
}

// The struct `name` that a function here is given; null when none is.
const clang::RecordDecl *absl_nullable StructNamed(const FuseProgram &program,
                                                   std::string_view name) {
  for (const auto &f : program.functions()) {
    for (const clang::ParmVarDecl *parameter : f->decl->parameters()) {
      if (IsRecord(parameter->getType(), name)) {
        return RecordOf(parameter->getType())->getDefinition();
      }
    }
  }
  return nullptr;
}

// The struct that the field `name` of `record` is, or points to; null when that
// is none.
const clang::RecordDecl *absl_nullable StructIn(
    const clang::RecordDecl *absl_nullable record, std::string_view name) {
  const clang::FieldDecl *field = FieldNamed(record, name);
  const clang::RecordDecl *in =
      field == nullptr ? nullptr : RecordOf(field->getType());
  return in == nullptr ? nullptr : in->getDefinition();
}

// ---- The paths ----

class OpenRunner : public ReplyRunner {
 public:
  // Where not `reply`, what is run is given a file whose open had one.
  OpenRunner(const ReplyFunctions &known,
             const clang::RecordDecl *absl_nullable open_file, bool reply)
      : ReplyRunner(known, reply), open_file_(open_file) {}

 protected:
  bool Stored(State &s, const Val &address, const Val &v,
              const Expr *absl_nonnull lvalue, std::string_view name) override;
  std::optional<Outcomes> Named(State &s, std::string_view name,
                                const CallExpr *absl_nonnull call,
                                const std::vector<Val> &given) override;
  bool Stays(std::string_view field) const override {
    return field == kOpenFile || field == kFile || ReplyRunner::Stays(field);
  }
  Val Argument(State &s, const clang::ParmVarDecl &parameter) override;
  void Returned(State &s, const Val &returned) override;
  Val Computed(State &s, const BinaryOperator *absl_nonnull e, const Val &v,
               const Val &left, const Val &right) override;

  bool MustKnowRequest() const override {
    return absl::c_any_of(
        running_, [&](const clang::FunctionDecl *absl_nonnull f) {
          const FuseFunction *ours = known().program().Ours(f);
          return ours != nullptr && AsksToOpen(*ours);
        });
  }

 private:
  bool HasHandle(const State &s, const Val &file) const {
    return SaidOf(s, file) == kOpenFile &&
           SaidOf(s, HeldIn(s, file, open_file_, "fh")) == kFh;
  }
  // Whether `file` is the one that the VFS gave to be opened, or released.
  static bool IsOpened(const State &s, const Val &file) {
    std::string_view said = SaidOf(s, file);
    return file.n == 0 && (said == kGivenFile || said == kFile);
  }
  Outcomes FinishOpen(State s, const std::vector<Val> &given);
  // One reference to the open file `file` is dropped.
  void Drop(State &s, const Val &file);

  const clang::RecordDecl *absl_nullable open_file_;  // struct fuse_file
  bool has_file_ = false;  // it is given a struct file
};

Val OpenRunner::Argument(State &s, const clang::ParmVarDecl &parameter) {
  if (!IsRecord(parameter.getType(), "file")) {
    return ReplyRunner::Argument(s, parameter);
  }
  if (std::exchange(has_file_, true)) {
    Refuse("it is given two files, and nothing says which of them is opened");
  }
  if (reply()) {
    return s.New({.field = std::string(kGivenFile)});
  }
  auto put = [&](const Val &at, const clang::RecordDecl *absl_nullable record,
                 std::string_view name, const Val &v) {
    const clang::FieldDecl *field = FieldNamed(record, name);
    if (field == nullptr) {
      Refuse(absl::StrCat("no `", name, "` is where a file has it"));
      return;
    }
    s.Put({at.base, at.n + PlaceOf(field)}, WidthOf(field), v);
  };
  Val open = s.New({.nonzero = true, .field = std::string(kOpenFile)});
  put(open, open_file_, "fh", s.New({.field = std::string(kFh)}));
  put(open, open_file_, "args", s.New({.nonzero = true}));
  Val file = s.New({.nonzero = true, .field = std::string(kFile)});
  put(file, RecordOf(parameter.getType())->getDefinition(), "private_data",
      open);
  return file;
}

// What a struct with the field `name` may be, of what is followed; empty for
// one that is not.
std::string_view KindWith(std::string_view name) {
  if (absl::StartsWith(name, "fuse_file.")) {
    return kOpenFile;
  }
  return absl::StartsWith(name, "file.") ? kFile : "";
}

bool OpenRunner::Stored(State &s, const Val &address, const Val &v,
                        const Expr *absl_nonnull lvalue,
                        std::string_view name) {
  PathBase &b = s.bases.at(address.base);
  if (b.allocated && b.field.empty() && absl::StartsWith(name, "fuse_file.")) {
    b.field = kOpenFile;
  }
  // One of the same kind that is not known may be one that is.
  std::string_view kind = KindWith(name);
  if (!kind.empty() && SaidOf(s, address) != kind) {
    for (const auto &[id, other] : s.bases) {
      if (other.field == kind) {
        s.Lose(id);
      }
    }
  }
  if (name == "file.private_data" && HasHandle(s, v)) {
    if (!IsOpened(s, StructAt(address, lvalue))) {
      Refuse("it puts an open file in another file than the one it opens");
    }
    Note(s, kInFile);
    b.field = kFile;
  }
  return false;
}

void OpenRunner::Drop(State &s, const Val &file) {
  if (!HasReply(s)) {
    return;  // the open had no reply, which this says nothing of
  }
  const clang::FieldDecl *release =
      FieldNamed(StructIn(open_file_, "args"), "release_args");
  const clang::FieldDecl *request = FieldNamed(
      StructIn(StructIn(open_file_, "args"), "release_args"), "args");
  Val at = HeldIn(s, file, open_file_, "args");
  if (request == nullptr || at.kind != Kind::kPointer) {
    Refuse("what it sends for an open file is not known");
    return;
  }
  at.n += PlaceOf(release) + PlaceOf(request);
  ReplyRequest made = {.at = at,
                       .args = RecordOf(request->getType())->getDefinition()};
  std::string_view opcode = known().OpcodeOf(made.Held(s, "opcode"));
  if ((opcode != "FUSE_RELEASE" && opcode != "FUSE_RELEASEDIR") ||
      SaidOf(s, made.Argument(s, kNumberBits)) != kFh) {
    Refuse("it drops an open file, and made no RELEASE of its handle");
    return;
  }
  Ended(s, absl::StrCat("+", opcode), kTwice);
}

OpenRunner::Outcomes OpenRunner::FinishOpen(State s,
                                            const std::vector<Val> &given) {
  if (!IsOpened(s, given[0])) {
    Refuse("it opens another file than the one that it is given");
  }
  GiveOthers(s, given);
  PathLog log = LogOf(s);
  bool in_file = log.erase(std::string(kInFile)) != 0;
  SetLog(s, log);
  Outcomes out = One(s, {.kind = Kind::kError});
  if (in_file) {
    Ended(s, kKept, kTwice);
  }
  Note(s, kOpened);
  out.push_back({.state = std::move(s), .returned = Val::Int(0)});
  return out;
}

Val OpenRunner::Computed(State &s, const BinaryOperator *absl_nonnull e,
                         const Val &v, const Val &left, const Val &right) {
  if (e->getOpcode() == clang::BO_And &&
      NameOfLvalue(e->getLHS()) == "file.f_mode" &&
      absl::StartsWith(WrittenAs(*e->getRHS(), Context()), "`FMODE_OPENED`")) {
    return LogOf(s).contains(kOpened) ? Val::NonZero() : Val::Int(0);
  }
  return ReplyRunner::Computed(s, e, v, left, right);
}

std::optional<OpenRunner::Outcomes> OpenRunner::Named(
    State &s, std::string_view name, const CallExpr *absl_nonnull call,
    const std::vector<Val> &given) {
  if (IsZeroedAllocation(name)) {
    Val made = s.New({.zeroed = true, .allocated = true});
    return One(std::move(s), made);
  }
  if (name == "finish_open") {
    return FinishOpen(std::move(s), given);
  }
  if (!Drops(call)) {
    return std::nullopt;
  }
  if (SaidOf(s, given[0]) != kOpenFile) {
    Refuse("it drops an open file that is not known");
    return Outcomes();
  }
  Drop(s, Val::At(given[0].base, 0));
  // Of what is done for the last one the row of who does it tells.
  return One(std::move(s), Val::Int(0));
}

void OpenRunner::Returned(State &s, const Val &returned) {
  std::optional<bool> fails = s.Truth(returned);
  if (!LogOf(s).contains(kInFile) || fails == true) {
    return;
  }
  if (!fails.has_value()) {
    Refuse("it returns what may be an error, with an open file in the file");
  }
  Ended(s, kKept, kTwice);
}

// ---- The rows ----

std::string Refusal(std::string_view kernel, const FuseFunction &f,
                    std::string_view why) {
  return absl::StrCat(kernel, " ", f.where,
                      " not derived: which open files it releases: ", why);
}

// The row of `f`, which has replies, or where not `reply` is given a file.
std::string Row(std::string_view kernel, const FuseFunction &f, bool reply,
                const ReplyFunctions &known, const Askers &askers) {
  OpenRunner runner(known, StructNamed(known.program(), "fuse_file"), reply);
  runner.Follow(f);
  if (!runner.why().empty()) {
    return Refusal(kernel, f, runner.why());
  }
  PathLog ends = runner.Ends();
  if (ends.empty()) {
    return Refusal(kernel, f, "it releases none");
  }
  std::string learned;
  std::optional<std::string> none = runner.Unended(learned);
  if (!none.has_value()) {
    return Refusal(
        kernel, f,
        absl::StrCat("it releases an open file nowhere, and has asked nothing "
                     "of the reply that says so: ",
                     learned));
  }
  return absl::StrCat(kernel, reply ? " open " : " release ", f.where, " | one",
                      *none, " | by=", absl::StrJoin(ends, ","),
                      " | for=", absl::StrJoin(askers.For(f.where), ", "));
}

// The row of `f`, which drops references to open files: what it asks before it
// sends what was made of one.
std::string LastRow(std::string_view kernel, const FuseFunction &f,
                    const ReplyFunctions &known, AllPaths &paths) {
  absl::btree_set<std::string> asked;
  bool sends = false;
  for (const Stmt *s : f.stmts) {
    const clang::FunctionDecl *callee = CalleeOf(s);
    if (callee == nullptr || !known.Sends(NameOf(callee))) {
      continue;
    }
    sends = true;
    for (const Expr *each : paths.Of(f).Deciding(llvm::cast<CallExpr>(s))) {
      asked.insert(WrittenAs(*each, f.decl->getASTContext()));
    }
  }
  return sends ? absl::StrCat(kernel, " release ", f.where,
                              " | the last `fuse_file.count` | after asking ",
                              absl::StrJoin(asked, ", "))
               : Refusal(kernel, f, "it drops one, and sends nothing");
}

}  // namespace

std::vector<std::string> OpenRows(std::string_view kernel,
                                  std::span<clang::ASTContext *const> units,
                                  std::string_view root,
                                  std::span<const std::string> requests,
                                  std::span<const Opcode> opcodes) {
  FuseProgram program(units, root);
  ReplyFunctions known(program, requests, opcodes, OpensItself);
  Askers askers(program, requests, opcodes);
  ErrorNames errors(units);
  AllPaths paths(program, errors);
  // Those that lead to who is `so`, and which no other of them leads to.
  auto first = [&](absl::FunctionRef<bool(const FuseFunction &)> so) {
    std::vector<const FuseFunction *> firsts;
    absl::flat_hash_set<const FuseFunction *> led;  // by another of them
    for (const auto &f : program.functions()) {
      absl::flat_hash_set<const FuseFunction *> to = program.LedToBy(*f);
      if (absl::c_any_of(to, [&](const FuseFunction *absl_nonnull one) {
            return so(*one);
          })) {
        firsts.push_back(f.get());
        to.erase(f.get());
        led.merge(to);
      }
    }
    std::erase_if(firsts, [&](const FuseFunction *absl_nonnull f) {
      return led.contains(f);
    });
    return firsts;
  };
  std::vector<std::string> rows;
  std::vector<const FuseFunction *> openers = first(AsksToOpen);
  rows.reserve(openers.size());
  for (const FuseFunction *f : openers) {
    rows.push_back(Row(kernel, *f, /*reply=*/true, known, askers));
  }
  for (const FuseFunction *f : first([](const FuseFunction &one) {
         return HasStoreOf(one, "fuse_release_in.fh");
       })) {
    if (!absl::c_linear_search(openers, f)) {
      rows.push_back(Row(kernel, *f, /*reply=*/false, known, askers));
    }
  }
  for (const auto &f : program.functions()) {
    if (absl::c_any_of(f->stmts, Drops)) {
      rows.push_back(LastRow(kernel, *f, known, paths));
    }
  }
  absl::c_sort(rows);
  return rows;
}

}  // namespace dcfs

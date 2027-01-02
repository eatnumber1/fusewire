// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The rows of one kernel (analysis.h):
//   fuse_extract --kernel=LABEL --bundle=FILE --excluded=FILE --read=FILE
//       --rules=FILE --callers=FILE,FILE --out=FILE --stats=FILE
//       --claims=DIRECTORY
// `--bundle` has what is read of the kernel (gather.h). `--read` and `--rules`
// are for read_functions.h, `--callers` sources outside fs/fuse whose functions
// call back its own with a reference to a file (references.h). `--excluded`
// lists the fs/fuse sources the config does not build (inputs.h).
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclBase.h"
#include "clang/Frontend/ASTUnit.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/answers.h"
#include "kernel/extract/argument_fields.h"
#include "kernel/extract/before_send.h"
#include "kernel/extract/bundle.h"
#include "kernel/extract/caller_locks.h"
#include "kernel/extract/configuration.h"
#include "kernel/extract/copies.h"
#include "kernel/extract/copy_whole.h"
#include "kernel/extract/counts.h"
#include "kernel/extract/end_once.h"
#include "kernel/extract/end_unproved.h"
#include "kernel/extract/enosys.h"
#include "kernel/extract/failures.h"
#include "kernel/extract/gather.h"
#include "kernel/extract/header_fields.h"
#include "kernel/extract/init_flags.h"
#include "kernel/extract/inputs.h"
#include "kernel/extract/locks.h"
#include "kernel/extract/lookups.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/opens.h"
#include "kernel/extract/outside_waits.h"
#include "kernel/extract/read_functions.h"
#include "kernel/extract/read_request.h"
#include "kernel/extract/refusers.h"
#include "kernel/extract/replies.h"
#include "kernel/extract/ring.h"
#include "kernel/extract/survey.h"
#include "kernel/extract/table.h"
#include "kernel/extract/unseen_forms.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorOr.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/MemoryBufferRef.h"
#include "llvm/Support/Signals.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"

// `--synchronous` is the funnel member that waits for the reply (analysis.h).
// The rows go to `--out`, facts of the run to `--stats`, and the claims about
// the source that prove rows to `--claims` (claims.h).
namespace {

constexpr char kUsage[] =
    "usage: fuse_extract --kernel=LABEL --bundle=FILE --excluded=FILE "
    "--read=FILE --rules=FILE --callers=FILE,FILE --bodies=FILE,FILE "
    "--outside=FILE,FILE --unproved=FILE --out=FILE --stats=FILE "
    "--claims=DIRECTORY\n";

// The funnel members that wait for the reply before they return (analysis.h,
// SliceOptions::synchronous), as read from fs/fuse: each calls
// __fuse_request_send, which sleeps in request_wait_answer until the request is
// finished. A kernel's is the first that it has: from 7.2 on
// __fuse_simple_request calls fuse_chan_send.
constexpr std::array<std::string_view, 2> kSynchronous = {
    "fuse_chan_send", "__fuse_simple_request"};

constexpr std::string_view kRoot = dcfs::kSourceName;

// The post-funnel stage the call-site rows leave unapplied (the fact check:
// dev.c's fuse_adjust_compat, called by the synchronous funnel only).
constexpr char kCompatStage[] = "fuse_adjust_compat";

// The consumers of a request's arguments the table says are modelled, with
// the model: dev.c's read of the arguments for /dev/fuse (the wire the
// guests' kernel_facts_fuse_requests_test observes), and dev_uring.c's copy of
// them, which is a part of what the `ring` rows derive (ring.h).
absl::btree_map<std::string, std::string> Modelled() {
  return {{"fuse_dev_do_read", "wire:dev"},
          {"fuse_uring_args_to_ring", "ring"}};
}

struct Flags {
  std::string kernel;
  std::string bundle;
  std::string excluded;
  std::string read;      // user_memory_read.txt (read_functions.h)
  std::string rules;     // reply_rules_read.txt, the same
  std::string callers;   // sources in the kernel's tree, by commas
  std::string bodies;    // the same, of what fs/fuse calls (end_once.h)
  std::string outside;   // the same (outside_waits.h)
  std::string unproved;  // end_unproved.txt
  std::string out;
  std::string stats;
  std::string claims;
};

absl::StatusOr<Flags> ParseFlags(const std::vector<std::string> &arguments) {
  Flags flags;
  for (std::string_view argument : arguments) {
    auto value = [&](std::string_view name, std::string &into) {
      std::string_view rest = argument;
      if (!absl::ConsumePrefix(&rest, name)) {
        return false;
      }
      into = std::string(rest);
      return true;
    };
    if (!value("--kernel=", flags.kernel) &&
        !value("--bundle=", flags.bundle) &&
        !value("--excluded=", flags.excluded) &&
        !value("--read=", flags.read) && !value("--rules=", flags.rules) &&
        !value("--callers=", flags.callers) &&
        !value("--bodies=", flags.bodies) &&
        !value("--outside=", flags.outside) &&
        !value("--unproved=", flags.unproved) && !value("--out=", flags.out) &&
        !value("--stats=", flags.stats) && !value("--claims=", flags.claims)) {
      return absl::InvalidArgumentError(absl::StrCat("unknown ", argument));
    }
  }
  if (flags.kernel.empty() || flags.bundle.empty() || flags.excluded.empty() ||
      flags.read.empty() || flags.rules.empty() || flags.callers.empty() ||
      flags.bodies.empty() || flags.outside.empty() || flags.unproved.empty() ||
      flags.out.empty() || flags.stats.empty() || flags.claims.empty()) {
    return absl::InvalidArgumentError("every flag is required");
  }
  return flags;
}

// Files are read and listed by LLVM and not by bedrock/testonly:files, which
// links bedrock's system calls: the analysis of the kernels, minutes long,
// would run again at each change of those.
absl::StatusOr<std::string> ReadFile(const std::string &path) {
  llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> buffer =
      llvm::MemoryBuffer::getFile(path);
  if (std::error_code error = buffer.getError()) {
    return dcfs::ErrnoToStatus(error.value(), path);
  }
  return (*buffer)->getBuffer().str();
}

absl::Status WriteFile(const std::string &path, std::string_view text) {
  std::error_code error;
  llvm::raw_fd_ostream file(path, error);
  if (!error) {
    file << text;
    file.close();
    error = file.error();
  }
  return error ? dcfs::ErrnoToStatus(error.value(), path) : absl::OkStatus();
}

// A kernel's files, from its bundle.
struct Tree {
  dcfs::Files files;

  // The text of `name` of the kernel's source.
  absl::StatusOr<std::string> Source(std::string_view name) const {
    auto file = files.find(absl::StrCat(kRoot, "/", name));
    if (file == files.end()) {
      return dcfs::NotFoundErrorBuilder() << "the kernel has no " << name;
    }
    return file->second;
  }

  // The `.c` files directly in `directory`, sorted.
  std::vector<std::string> Sources(std::string_view directory) const {
    std::vector<std::string> names;
    for (const auto &[path, text] : files) {
      std::string_view name = path;
      if (absl::ConsumePrefix(&name, absl::StrCat(kRoot, "/")) &&
          absl::EndsWith(name, ".c") &&
          name.substr(0, name.rfind('/')) == directory) {
        names.emplace_back(name);
      }
    }
    return names;
  }

  // The files where Clang looks for them, from the directory of the build. They
  // are not copied.
  absl::StatusOr<llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>> ForClang()
      const {
    auto system = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
    for (const auto &[path, text] : files) {
      if (!system->addFileNoOwn(path, /*ModificationTime=*/0,
                                llvm::MemoryBufferRef(text, path))) {
        return dcfs::AlreadyExistsErrorBuilder() << "another file is " << path;
      }
    }
    if (std::error_code error =
            system->setCurrentWorkingDirectory(dcfs::kBuildName)) {
      return dcfs::ErrnoToStatus(error.value(), dcfs::kBuildName);
    }
    return system;
  }
};

// Whether LLVM's asserts are on in this program, in the code compiled here
// and in the LLVM libraries it links, each decided by NDEBUG at its own
// compile. The `-debug` option of Support/Debug.cpp exists only when that
// file was compiled without NDEBUG, so its presence says the library has its
// asserts. The table's rows are valid only if they are.
bool LlvmAssertionsAreOn() {
#ifdef NDEBUG
  return false;
#else
  return llvm::cl::getRegisteredOptions().contains("debug");
#endif
}

struct Units {
  std::vector<std::unique_ptr<clang::ASTUnit>> units = {};
  std::vector<clang::ASTContext *> contexts = {};
};

// The units of `files`, compiled as `log` says, with `__user` in their types.
absl::StatusOr<Units> ParseUnits(const Tree &tree,
                                 const std::vector<std::string> &files,
                                 std::string_view log) {
  Units parsed;
  ASSIGN_OR_RETURN(llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> includes,
                   tree.ForClang());
  for (const std::string &file : files) {
    ASSIGN_OR_RETURN(std::vector<std::string> compile,
                     dcfs::CompileArguments(log, file));
    std::vector<std::string> arguments = {"-x", "c"};
    arguments.insert(arguments.end(), compile.begin(), compile.end());
    arguments.insert(arguments.end(), dcfs::kUserTags.begin(),
                     dcfs::kUserTags.end());
    std::string path = absl::StrCat(kRoot, "/", file);
    ASSIGN_OR_RETURN(std::string code, tree.Source(file));
    ASSIGN_OR_RETURN(std::unique_ptr<clang::ASTUnit> unit,
                     dcfs::ParseUnit(code, arguments, path, includes));
    parsed.contexts.push_back(&unit->getASTContext());
    parsed.units.push_back(std::move(unit));
  }
  return parsed;
}

// The one of kSynchronous that waits in the kernel of `units`.
absl::StatusOr<std::string> Synchronous(
    std::span<clang::ASTContext *const> units) {
  absl::btree_set<std::string> defined;
  for (const clang::ASTContext *unit : units) {
    for (const clang::Decl *decl : unit->getTranslationUnitDecl()->decls()) {
      const auto *function = llvm::dyn_cast<clang::FunctionDecl>(decl);
      if (function != nullptr && function->doesThisDeclarationHaveABody()) {
        defined.insert(function->getNameAsString());
      }
    }
  }
  for (std::string_view name : kSynchronous) {
    if (defined.contains(name)) return std::string(name);
  }
  return dcfs::NotFoundErrorBuilder()
         << "no function that waits for a reply is known: "
         << absl::StrJoin(kSynchronous, ", ");
}

absl::StatusOr<std::vector<std::string>> Run(const Flags &flags) {
  ASSIGN_OR_RETURN(std::string bundle, ReadFile(flags.bundle));
  Tree tree;
  ASSIGN_OR_RETURN(tree.files, dcfs::Unbundled(bundle));
  const std::string &log = tree.files[std::string(dcfs::kCommandsName)];
  ASSIGN_OR_RETURN(std::string excluded, ReadFile(flags.excluded));
  ASSIGN_OR_RETURN(dcfs::UnitSplit split,
                   dcfs::SplitUnits(tree.Sources("fs/fuse"),
                                    dcfs::ListLines(excluded), log));
  RETURN_IF_ERROR(WriteFile(
      flags.stats,
      absl::StrFormat("assertions: %s\nunits: %u analysed, %u excluded\n",
                      LlvmAssertionsAreOn() ? "on" : "off",
                      split.analysed.size(), split.excluded.size())));
  ASSIGN_OR_RETURN(std::string read_list, ReadFile(flags.read));
  ASSIGN_OR_RETURN(std::string rules_list, ReadFile(flags.rules));
  auto file = [&](const std::string &name) { return tree.Source(name); };
  ASSIGN_OR_RETURN(dcfs::ReadFunctions read, dcfs::ReadIn(read_list, file));
  ASSIGN_OR_RETURN(dcfs::ReadFunctions rules, dcfs::ReadIn(rules_list, file));
  ASSIGN_OR_RETURN(Units parsed, ParseUnits(tree, split.analysed, log));
  std::vector<clang::ASTContext *> &contexts = parsed.contexts;
  ASSIGN_OR_RETURN(std::string synchronous, Synchronous(contexts));
  std::vector<std::string> by_hand =
      dcfs::HandBuiltRows(flags.kernel, contexts, kRoot);
  // The functions that build a request by hand, by the rows that say how.
  absl::btree_set<std::string> hand_built;
  for (const std::string &row : by_hand) {
    if (absl::StrContains(row, " | header=")) {
      std::string_view where = row;
      absl::ConsumePrefix(&where, absl::StrCat(flags.kernel, " "));
      hand_built.emplace(where.substr(0, where.find('#')));
    }
  }
  dcfs::WholeCopies whole =
      dcfs::FollowWholeCopies(flags.kernel, contexts, kRoot);
  read.insert(whole.functions.begin(), whole.functions.end());
  ASSIGN_OR_RETURN(
      std::vector<std::string> copies,
      dcfs::CopyRows(flags.kernel, contexts, kRoot, hand_built, read));
  ASSIGN_OR_RETURN(std::vector<std::string> rows,
                   dcfs::KernelRows(flags.kernel, contexts, kRoot,
                                    {.stages = {kCompatStage},
                                     .synchronous = {synchronous}}));
  ASSIGN_OR_RETURN(Units callers,
                   ParseUnits(tree, absl::StrSplit(flags.callers, ','), log));
  rows = dcfs::Counted(flags.kernel, contexts, callers.contexts, kRoot,
                       std::move(rows));
  ASSIGN_OR_RETURN(std::vector<dcfs::Opcode> declared,
                   dcfs::DeclaredOpcodes(flags.kernel, contexts));
  ASSIGN_OR_RETURN(
      dcfs::Replies replies,
      dcfs::ReplyRows(flags.kernel, contexts, kRoot, rules, rows, declared));
  RETURN_IF_ERROR(
      WriteFile(absl::StrCat(flags.claims, "/list.txt"),
                absl::StrCat(absl::StrJoin(replies.claims.list, "\n"), "\n")));
  for (const auto &[source, text] : replies.claims.files) {
    RETURN_IF_ERROR(WriteFile(
        absl::StrCat(flags.claims, source.substr(source.rfind('/'))), text));
  }
  std::vector<std::string> may = replies.rows;
  may.insert(may.end(), replies.refusals.begin(), replies.refusals.end());
  std::vector<std::string> refusers =
      dcfs::RefusersRows(flags.kernel, contexts, kRoot, may);
  ASSIGN_OR_RETURN(
      std::vector<std::string> before,
      dcfs::BeforeSendRows(flags.kernel, contexts, kRoot, rows, declared));
  std::vector<std::string> lookups =
      dcfs::LookupRows(flags.kernel, contexts, kRoot, rows, declared);
  std::vector<std::string> opens =
      dcfs::OpenRows(flags.kernel, contexts, kRoot, rows, declared);
  std::vector<std::string> enosys =
      dcfs::EnosysRows(flags.kernel, contexts, kRoot, rows, declared);
  std::vector<std::string> init = dcfs::InitRows(flags.kernel, contexts, kRoot);
  std::vector<std::string> locks =
      dcfs::LockRows(flags.kernel, contexts, kRoot, rows, declared);
  std::vector<std::string> called =
      dcfs::CallerLockRows(flags.kernel, contexts, callers.contexts, kRoot);
  locks.insert(locks.end(), called.begin(), called.end());
  ASSIGN_OR_RETURN(Units outside,
                   ParseUnits(tree, absl::StrSplit(flags.outside, ','), log));
  std::vector<clang::ASTContext *> others = callers.contexts;
  others.insert(others.end(), outside.contexts.begin(), outside.contexts.end());
  std::vector<std::string> waits = dcfs::OutsideWaitRows(
      flags.kernel, contexts, others, kRoot, rows, declared);
  locks.insert(locks.end(), waits.begin(), waits.end());
  ASSIGN_OR_RETURN(Units bodies,
                   ParseUnits(tree, absl::StrSplit(flags.bodies, ','), log));
  ASSIGN_OR_RETURN(std::string unproved_list, ReadFile(flags.unproved));
  ASSIGN_OR_RETURN(dcfs::UnprovedFacts unproved,
                   dcfs::ParseUnproved(unproved_list));
  std::vector<std::string> end_once =
      dcfs::EndOnceRows(flags.kernel, contexts, kRoot, rows, callers.contexts,
                        bodies.contexts, unproved);
  ASSIGN_OR_RETURN(std::vector<std::string> configuration,
                   dcfs::ConfigurationRows(flags.kernel, tree.files));
  std::vector<std::string> headers =
      dcfs::HeaderRows(flags.kernel, contexts, kRoot);
  headers.insert(headers.end(), copies.begin(), copies.end());
  for (std::vector<std::string> more :
       {dcfs::ConsumerRows(flags.kernel, contexts, kRoot, Modelled(), headers),
        dcfs::CompatRows(flags.kernel, contexts, kRoot, kCompatStage),
        dcfs::RingRows(flags.kernel, contexts, kRoot), std::move(whole.rows),
        dcfs::ReadRequestRows(flags.kernel, contexts, kRoot),
        dcfs::UnseenForms(flags.kernel, contexts, kRoot),
        dcfs::ArgumentFieldRows(flags.kernel, contexts, kRoot),
        std::move(configuration), std::move(by_hand), std::move(headers),
        std::move(replies.rows), std::move(replies.refusals),
        std::move(refusers), dcfs::FailureRows(flags.kernel, contexts, kRoot),
        std::move(before), std::move(lookups), std::move(opens),
        std::move(enosys), std::move(init), std::move(locks),
        std::move(end_once)}) {
    rows.insert(rows.end(), more.begin(), more.end());
  }
  std::vector<std::string> not_shown = dcfs::SendsNotShown(flags.kernel, rows);
  rows.insert(rows.end(), not_shown.begin(), not_shown.end());
  rows = dcfs::WithAnswers(flags.kernel, contexts, kRoot, std::move(rows));
  RETURN_IF_ERROR(dcfs::AllDerived(flags.kernel, rows));
  ASSIGN_OR_RETURN(std::vector<std::string> opcode_rows,
                   dcfs::OpRows(flags.kernel, declared, rows));
  rows.insert(rows.end(), opcode_rows.begin(), opcode_rows.end());
  std::ranges::sort(rows);
  // More than one kind of row says what a name is (`value`).
  rows.erase(std::ranges::unique(rows).begin(), rows.end());
  return rows;
}

}  // namespace

int main(int argc, char **argv) {
  llvm::sys::PrintStackTraceOnErrorSignal(argv[0]);
  std::span<char *> args = dcfs::SpanOf(argv, static_cast<size_t>(argc));
  std::span<char *> rest = args.subspan(1);
  absl::StatusOr<Flags> flags =
      ParseFlags(std::vector<std::string>(rest.begin(), rest.end()));
  if (!flags.ok()) {
    absl::FPrintF(stderr, "fuse_extract: %s\n%s", flags.status().ToString(),
                  kUsage);
    return 2;
  }
  absl::StatusOr<std::vector<std::string>> rows = Run(*flags);
  if (!rows.ok()) {
    absl::FPrintF(stderr, "fuse_extract: %s\n", rows.status().ToString());
    return 1;
  }
  absl::Status written =
      WriteFile(flags->out, absl::StrCat(absl::StrJoin(*rows, "\n"), "\n"));
  if (!written.ok()) {
    absl::FPrintF(stderr, "fuse_extract: %v\n", written);
    return 1;
  }
  return 0;
}

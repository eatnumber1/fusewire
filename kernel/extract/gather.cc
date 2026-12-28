// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/gather.h"

#include <system_error>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "bedrock/status.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Frontend/Utils.h"
#include "clang/Tooling/Tooling.h"
#include "kernel/extract/bundle.h"
#include "kernel/extract/inputs.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/ErrorOr.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"

namespace dcfs {
namespace {

// Every file that is included, those of the system too: the kernel has none, so
// one here is a mistake that the bundle's reader should not find first.
class Includes : public clang::DependencyCollector {
 public:
  bool needSystemDependencies() override { return true; }
};

class ListIncludes : public clang::PreprocessOnlyAction {
 public:
  explicit ListIncludes(absl_nonnull std::shared_ptr<Includes> into)
      : into_(std::move(into)) {}

 protected:
  bool BeginSourceFileAction(clang::CompilerInstance &compiler) override {
    into_->attachToPreprocessor(compiler.getPreprocessor());
    return clang::PreprocessOnlyAction::BeginSourceFileAction(compiler);
  }

 private:
  absl_nonnull std::shared_ptr<Includes> into_;
};

class Gatherer {
 public:
  Gatherer(llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> disk,
           const PreparedTree &tree)
      : disk_(std::move(disk)), tree_(tree) {}

  absl::StatusOr<Files> Gather(const std::vector<std::string> &wanted) {
    if (std::error_code error =
            disk_->setCurrentWorkingDirectory(tree_.build)) {
      return ErrnoToStatus(error.value(), tree_.build);
    }
    ASSIGN_OR_RETURN(std::string log, Text(tree_.log));
    std::vector<CompileCommand> commands = CompileCommands(log);
    if (commands.empty()) {
      return NotFoundErrorBuilder() << "no compile command in " << tree_.log;
    }
    absl::btree_set<std::string> lines;
    for (const CompileCommand &command : commands) {
      lines.insert(Renamed(command.line));
      RETURN_IF_ERROR(AddUnit(command));
    }
    for (const std::string &path : wanted) {
      RETURN_IF_ERROR(AddWanted(absl::StrCat(tree_.source, "/", path)));
    }
    std::string &sorted = files_[std::string(kCommandsName)];
    for (const std::string &line : lines) {
      absl::StrAppend(&sorted, line, "\n");
    }
    return std::move(files_);
  }

 private:
  std::string Renamed(std::string_view text) const {
    return absl::StrReplaceAll(
        text, {{tree_.source, kSourceName}, {tree_.build, kBuildName}});
  }

  absl::StatusOr<std::string> Text(const std::string &path) const {
    llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> buffer =
        disk_->getBufferForFile(path);
    if (std::error_code error = buffer.getError()) {
      return ErrnoToStatus(error.value(), path);
    }
    return (*buffer)->getBuffer().str();
  }

  // `path` may be relative to the build's directory, and have `..` in it.
  absl::Status Add(llvm::StringRef path) {
    llvm::SmallString<0> whole = path;
    llvm::sys::path::make_absolute(tree_.build, whole);
    llvm::sys::path::remove_dots(whole, /*remove_dot_dot=*/true);
    std::string name = whole.str().str();
    ASSIGN_OR_RETURN(std::string text, Text(name));
    files_[Renamed(name)] = Renamed(text);
    return absl::OkStatus();
  }

  // The source of `command` and all it includes.
  absl::Status AddUnit(const CompileCommand &command) {
    ASSIGN_OR_RETURN(std::string code, Text(command.source));
    auto includes = std::make_shared<Includes>();
    std::vector<std::string> arguments = {"-x", "c"};
    arguments.insert(arguments.end(), command.arguments.begin(),
                     command.arguments.end());
    if (!clang::tooling::runToolOnCodeWithArgs(
            std::make_unique<ListIncludes>(includes), code, disk_, arguments,
            command.source)) {
      return InvalidArgumentErrorBuilder()
             << "Clang could not preprocess " << command.source;
    }
    RETURN_IF_ERROR(Add(command.source));
    for (const std::string &path : includes->getDependencies()) {
      RETURN_IF_ERROR(Add(path));
    }
    return absl::OkStatus();
  }

  absl::Status AddWanted(const std::string &path) {
    llvm::ErrorOr<llvm::vfs::Status> status = disk_->status(path);
    if (!status) return absl::OkStatus();
    if (!status->isDirectory()) return Add(path);
    std::error_code error;
    for (llvm::vfs::directory_iterator entry = disk_->dir_begin(path, error);
         !error && entry != llvm::vfs::directory_iterator();
         entry.increment(error)) {
      if (absl::EndsWith(std::string_view(entry->path()), ".c")) {
        RETURN_IF_ERROR(Add(entry->path()));
      }
    }
    return error ? ErrnoToStatus(error.value(), path) : absl::OkStatus();
  }

  llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> disk_;
  const PreparedTree &tree_;
  Files files_;
};

}  // namespace

absl::StatusOr<Files> Gathered(
    llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> disk,
    const PreparedTree &tree, const std::vector<std::string> &wanted) {
  return Gatherer(std::move(disk), tree).Gather(wanted);
}

}  // namespace dcfs

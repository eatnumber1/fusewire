// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the analysis reads of a kernel's tree: the action that prepares the
// tree keeps it in a bundle (bundle.h), and no more of the kernel.
#ifndef KERNEL_EXTRACT_GATHER_H_
#define KERNEL_EXTRACT_GATHER_H_

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "kernel/extract/bundle.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/Support/VirtualFileSystem.h"

namespace dcfs {

// What a bundle names the kernel's source, the directory it is built in, and
// the file with the compile commands.
inline constexpr std::string_view kSourceName = "/linux";
inline constexpr std::string_view kBuildName = "/build";
inline constexpr std::string_view kCommandsName = "/build/compile.log";

// A kernel's tree that is prepared, where it is on disk.
struct PreparedTree {
  std::string source;
  std::string build;
  std::string log;  // what `make V=1` printed
};

// The files of `tree`, by their names in a bundle: each source that the log
// compiles and each file that one includes, as Clang's preprocessor finds them;
// the files `wanted` of the source, and the `.c` files directly in those that
// are directories, but for any the kernel lacks; and the compile commands,
// sorted, as kCommandsName. The texts have the same names in them, so they do
// not depend on where the tree was. `disk` is read from, and its working
// directory changes.
absl::StatusOr<Files> Gathered(
    llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> disk,
    const PreparedTree &tree, const std::vector<std::string> &wanted);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_GATHER_H_

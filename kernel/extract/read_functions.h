// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The kernel's functions whose doing with user memory a person has read
// (user_memory_read.txt): what each does, where its source is, and, for each
// kernel, the digest of what was read. A body that is another asks to be read
// again (design: "The copy to the daemon").
#ifndef KERNEL_EXTRACT_READ_FUNCTIONS_H_
#define KERNEL_EXTRACT_READ_FUNCTIONS_H_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/functional/function_ref.h"
#include "absl/status/statusor.h"

namespace dcfs {

struct ReadFunction {
  enum class Does {
    kOut,      // copies to user memory what its argument `bytes` leads to
    kIn,       // copies from user memory
    kPages,    // gives the pages of user memory: who uses them copies
    kNothing,  // none of these
    kCopier,   // of fs/fuse: copies between a copy state and argument `bytes`
    kInside,   // of fs/fuse: uses a copy state's pages, and copies nothing else
    kAmount,   // of fs/fuse: how much of a request it copies was read
    kRule,     // holds what the daemon wrote to `words`
    kCounted   // of fs/fuse: sends an object when its count ends (counts.h)
  };
  Does does = Does::kNothing;
  std::optional<unsigned> bytes = std::nullopt;
  std::string words = {};
  // The functions read for it, itself first.
  std::vector<std::string> sources = {};
};
using ReadFunctions = absl::btree_map<std::string, ReadFunction>;

// One of a function's `sources`: `FILE:NAME`, then `?` when a kernel may have
// none, then `=` when a call of it leaves a count as it was (counts.h).
struct Source {
  std::string where;  // FILE:NAME
  bool optional = false;
  bool settled = false;
};
Source ParseSource(std::string_view source);

// The text of each definition of the function, the macro or the initialised
// table `name` in `source`, one after the other, with one space for each run of
// white space; empty when there is none. A definition
// starts at a line that does not start with a space and ends at the first line
// that starts with `}`, as the kernel's style has it; a macro's is its
// `#define` and the lines that continue it; a table's starts at the line that
// ends in `NAME = {` or `NAME[] = {`.
std::string DefinitionsOf(std::string_view source, std::string_view name);

// The functions of `list` that `kernel` has, with what each does. `list` has a
// line for each function,
//   read NAME | DOES | FILE:FUNC FILE:FUNC | what it does, in words
// where DOES is `out N`, `in`, `pages`, `nothing`, `copier N`, `inside`,
// `amount`, `counted` or `rule`, whose NAME is the rule's, and a line for each
// kernel,
// `KERNEL NAME DIGEST`, or `KERNEL NAME absent`. `file` gives the text of a
// file of the kernel's tree; `FILE:FUNC?` may be in none (ParseSource). Fails,
// with the line to write once it is read, for each function whose text has
// another digest than the list says, or none.
absl::StatusOr<ReadFunctions> ReadIn(
    std::string_view list, std::string_view kernel,
    absl::FunctionRef<absl::StatusOr<std::string>(const std::string &)> file);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_READ_FUNCTIONS_H_

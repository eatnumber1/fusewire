// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_REPLY_RULES_TEXT_H_
#define PROOFS_REPLY_RULES_TEXT_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// The text of reply_rules.h for the kernels of `tables` (kernels.h), from the
// rows of the kernel's write of an answer (fs/fuse/dev.c:fuse_dev_do_write):
//   WriteRefusalsOfAnyKernel    each condition at which one or more kernels
//                               refuse an answer, as the kernel's source has it
//   IsOfNoRequestToEveryKernel  whether each kernel takes the unique for that
//                               of something else than a request
// An error, not a header, for a row this cannot read, for a condition of what
// it does not know, for an error that no row says the reason of, and for a
// release that has no refusal: each would be a rule that the proof never sees.
absl::StatusOr<std::string> ReplyRulesHeader(
    std::span<const ReleaseTable> tables);

// Where the write of an answer returns an error, one for each place:
// `RELEASES CONDITIONS | ERRORS`, with the releases that have it as the table
// writes them. The header does not say when a kernel has lost one.
absl::StatusOr<std::vector<std::string>> RefusalsByRelease(
    std::string_view file);

}  // namespace dcfs

#endif  // PROOFS_REPLY_RULES_TEXT_H_

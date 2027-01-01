// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_INIT_ANSWER_TEXT_H_
#define PROOFS_INIT_ANSWER_TEXT_H_

#include <span>
#include <string>
#include <string_view>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// The text of init_answer.h for the kernels of `tables` (kernels.h): the
// answers to an INIT that a kernel may refuse, and those of which it may take a
// limit, from the `init sets` rows. What a row asks of the kernel itself, and
// of the answer in words this does not know, may hold: it makes more answers
// refused and more limits taken, never fewer. An error for a release that
// refuses no answer or takes no such limit, and for a row this cannot read.
absl::StatusOr<std::string> InitAnswerHeader(
    std::span<const ReleaseTable> tables);

}  // namespace dcfs

#endif  // PROOFS_INIT_ANSWER_TEXT_H_

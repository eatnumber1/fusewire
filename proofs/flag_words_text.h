// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_FLAG_WORDS_TEXT_H_
#define PROOFS_FLAG_WORDS_TEXT_H_

#include <cstdint>
#include <span>
#include <string>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// The text of flag_words.h for the kernels of `tables` (kernels.h): of each
// flag word of the requests' structs, the bits that any of them may set after
// an answer to INIT that grants no flag but those of `granted`, from the rows
// `FUNC stores STRUCT.FIELD as |= FLAG`. A word of which a kernel has no row,
// or a store that is not of a flag, is not in the header's list: it may have
// every bit. A bit that not every kernel sets has a comment with those that do.
// An error for a kernel without a row of a field,
// and for one with two rows of what a function stores in a field.
absl::StatusOr<std::string> FlagWordsHeader(
    std::span<const ReleaseTable> tables, uint64_t granted);

}  // namespace dcfs

#endif  // PROOFS_FLAG_WORDS_TEXT_H_

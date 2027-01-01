// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_REQUEST_LEN_TEXT_H_
#define PROOFS_REQUEST_LEN_TEXT_H_

#include <span>
#include <string>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// The text of request_len.h for the kernels of `tables` (kernels.h): what the
// `len` of a request's header counts beside the sizes of its arguments, from
// the `header len` rows. An error for a kernel without one, and for a `len`
// that is said in another way.
absl::StatusOr<std::string> RequestLenHeader(
    std::span<const ReleaseTable> tables);

}  // namespace dcfs

#endif  // PROOFS_REQUEST_LEN_TEXT_H_

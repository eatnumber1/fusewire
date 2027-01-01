// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_ZERO_FIELDS_TEXT_H_
#define PROOFS_ZERO_FIELDS_TEXT_H_

#include <span>
#include <string>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// The text of zero_fields.h for the kernels of `tables` (kernels.h): the fields
// of the requests' structs that each of them leaves 0, from the rows
// `field STRUCT.FIELD is 0`. A field of which a kernel says anything else, or
// nothing, is none of them. An error for a kernel without a row of a field.
absl::StatusOr<std::string> ZeroFieldsHeader(
    std::span<const ReleaseTable> tables);

}  // namespace dcfs

#endif  // PROOFS_ZERO_FIELDS_TEXT_H_

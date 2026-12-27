// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_ROW_SHAPES_TEXT_H_
#define PROOFS_ROW_SHAPES_TEXT_H_

#include <string>
#include <string_view>

#include "absl/status/statusor.h"

namespace dcfs {

// The text of row_shapes.h for `table` (kernel/extract/table.txt). An
// error, not a header, for a derived row ParseRowShape refuses or that has no
// `op=` or no `in=`: such a row would be a shape the proofs never see.
absl::StatusOr<std::string> RowShapesHeader(std::string_view table);

}  // namespace dcfs

#endif  // PROOFS_ROW_SHAPES_TEXT_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef PROOFS_ROW_SHAPES_TEXT_H_
#define PROOFS_ROW_SHAPES_TEXT_H_

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// What a daemon may say in its answer to INIT.
struct InitAnswers {
  uint32_t minor = 0;    // always this one
  uint64_t granted = 0;  // each flag that it may grant, the upper 32 included
};

// The text of row_shapes.h for the kernels of `tables` (kernels.h): the shape
// of each request that any of them sends a daemon with such `answers`.
// A shape is left out only where the kernel's own rows say that it does not
// come after them; what the rows leave open may come. An error, not a smaller
// header, for a row that this cannot read, for a release that lacks a row which
// this rests on, for one that rewrites requests at that minor, and for a
// request that may come in two shapes: the decoder takes one.
absl::StatusOr<std::string> RowShapesHeader(
    std::span<const ReleaseTable> tables, const InitAnswers &answers);

}  // namespace dcfs

#endif  // PROOFS_ROW_SHAPES_TEXT_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which kinds of rows of kernel/extract/table.txt each fact reads, and whether
// it says of each of their gaps (kernel/extract/row_gaps.txt) that it rests on
// it, or why not.
#ifndef PROOFS_FACT_GAPS_H_
#define PROOFS_FACT_GAPS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"
#include "kernel/extract/row_gaps.h"

namespace dcfs {

// What a fact can be made of: the argument KIND of table_header_gen, and the
// kinds of the rows that its generator reads, as KindOfRow has them. One that a
// generator only refuses is among them, for the generator gets no other row.
struct FactRows {
  std::string_view kind;
  std::vector<std::string_view> rows;
};
std::span<const FactRows> EachFactRows();

// The tables with the rows alone that a fact of `kind` reads. An error for a
// kind that there is not.
absl::StatusOr<std::vector<ReleaseTable>> TablesOfFact(
    std::string_view kind, std::vector<ReleaseTable> tables);

// The ids of gaps of which a fact says that it rests on them (`owed`), or that
// it does not (`not_owed`).
struct Said {
  std::vector<std::string> owed;
  std::vector<std::string> not_owed;
};

// What is wrong with what a fact of `kind` says, a line each: a gap of a row
// that it reads, or of every row, of which it says nothing, or both; and a gap
// that `gaps` no longer has. It may rest on a gap of other rows too, and on
// what has another id than a gap's.
absl::StatusOr<std::vector<std::string>> WrongInWhatIsSaid(
    std::string_view kind, const Said &said, std::span<const RowGap> gaps);

}  // namespace dcfs

#endif  // PROOFS_FACT_GAPS_H_

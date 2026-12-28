// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The checked-in table of what each request carries, and what a test says
// when the kernels' own source no longer gives it.
#ifndef KERNEL_EXTRACT_TABLE_H_
#define KERNEL_EXTRACT_TABLE_H_

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace dcfs {

// The checked-in files the rows of the kernels make: the table (table.txt has
// the grammar), and the conditions on what the daemon wrote that are not shown
// to refuse anything (replies.h, kAskedRow).
enum class RowKind { kTable, kCondition };

// The file `line` belongs to.
RowKind KindOf(std::string_view line);

// The text of a condition's row.
inline constexpr std::string_view kAskedRow = " asks `";

// What a derived row has in the place of ` | op=` when the object it is of was
// sent before a request was made of it: `opcode=0[never stored]`, or
// `opcode=any[STRUCT.FIELD]`, the bytes of that field.
inline constexpr std::string_view kUnfilledRow = " | opcode=";

// What ends such a row, before the name of the function that sends it, when the
// object is always filled by then (counts.h).
inline constexpr std::string_view kUnsent = " | unsent=";

// The `op=N[TEXT]` field of a row.
struct OpField {
  int64_t value = 0;
  std::string text;  // `N[TEXT]`
};

// The field a row's ` | op=` starts: the first one outside backticks (which
// quote C source), up to the next ` | `. nullopt when the row has none; an
// error naming the row when the field is there and N is not a number.
absl::StatusOr<std::optional<OpField>> OpFieldOf(std::string_view row);

// An error with every row of `rows` that says that something of `kernel` could
// not be derived: a table that lacks it would say less than it seems to, so
// there is none until the analysis can. Such a row says ` not derived` or
// ` not modelled` outside backticks, or is of an object that may be sent before
// a request was made of it (kUnfilledRow, and not kUnsent).
absl::Status AllDerived(std::string_view kernel,
                        std::span<const std::string> rows);

// The file of `kind`: the comment lines of `old_file` (its header, edited by
// hand), then the rows of that kind from `row_texts`, as MergeTables writes
// them (releases.h). Each text is of one kernel, and each of its lines starts
// with that kernel's release; an error where one does not.
absl::StatusOr<std::string> BuildFile(std::string_view old_file,
                                      const std::vector<std::string> &row_texts,
                                      RowKind kind);

// The rows of one release for another architecture, and for x86-64.
struct ArchitectureRows {
  std::string_view name;  // `7.4 mips`
  std::string_view rows;
  std::string_view x86_64;
};

// The file of the rows that are not x86-64's (architectures.txt): the comment
// lines of `old_file`, then for each of `architectures` a line with its name,
// and the lines of DiffTable, `- ROW` of x86-64 and `+ ROW` of its own.
std::string ArchitecturesFile(std::string_view old_file,
                              std::span<const ArchitectureRows> architectures);

// The lines only `expected` has as `- LINE` and those only `actual` has as
// `+ LINE`, in sorted order; empty when the tables are the same.
std::string DiffTable(std::string_view expected, std::string_view actual);

// What a test fails with when the tables differ: the diff and the command
// that regenerates the checked-in file.
std::string TableMismatch(std::string_view expected, std::string_view actual,
                          std::string_view regenerate);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_TABLE_H_

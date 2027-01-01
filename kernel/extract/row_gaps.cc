// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/row_gaps.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"

namespace dcfs {
namespace {

constexpr std::string_view kNoGap = "-";

bool IsId(std::string_view text) {
  return absl::ConsumePrefix(&text, "G") && !text.empty() &&
         absl::c_all_of(text, absl::ascii_isdigit);
}

absl::StatusOr<RowGap> ReadLine(std::string_view line) {
  constexpr size_t kFields = 3;  // KIND, GAP and WORDS (row_gaps.txt)
  std::vector<std::string> fields = absl::StrSplit(line, " | ");
  if (fields.size() != kFields || (fields[1] != kNoGap && !IsId(fields[1]))) {
    return bedrock::InvalidArgumentErrorBuilder()
           << "no `KIND | GAP | WORDS`: " << line;
  }
  return RowGap{.kind = fields[0],
                .id = fields[1] == kNoGap ? "" : fields[1],
                .words = fields[2]};
}

}  // namespace

absl::StatusOr<std::vector<RowGap>> ReadRowGaps(std::string_view file) {
  std::vector<RowGap> gaps;
  for (std::string_view line : absl::StrSplit(file, '\n', absl::SkipEmpty())) {
    if (line.starts_with('#')) {
      continue;
    }
    ASSIGN_OR_RETURN(RowGap gap, ReadLine(line));
    if (absl::c_any_of(gaps, [&](const RowGap &other) {
          return other.kind == gap.kind && (gap.id.empty() || other.id.empty());
        })) {
      return bedrock::InvalidArgumentErrorBuilder()
             << "a kind without a gap has another line: " << line;
    }
    gaps.push_back(std::move(gap));
  }
  return gaps;
}

std::string_view KindOfRow(std::string_view row) {
  std::vector<std::string_view> words = absl::StrSplit(row, ' ');
  bool has_function = words.size() > 1 && words[0].starts_with("fs/");
  std::string_view kind = words[has_function ? 1 : 0];
  return kind.substr(0, kind.find_first_of("#:"));
}

}  // namespace dcfs

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/bundle.h"

#include <cstddef>
#include <string>
#include <string_view>

#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "bedrock/status.h"

namespace dcfs {

std::string Bundled(const Files &files) {
  std::string text;
  for (const auto &[name, bytes] : files) {
    absl::StrAppend(&text, name, " ", bytes.size(), "\n", bytes);
  }
  return text;
}

absl::StatusOr<Files> Unbundled(std::string_view text) {
  Files files;
  while (!text.empty()) {
    std::string_view head = text.substr(0, text.find('\n'));
    size_t space = head.find(' ');
    size_t size = 0;
    if (head.size() == text.size() || space == std::string_view::npos ||
        !absl::SimpleAtoi(head.substr(space + 1), &size) ||
        size > text.size() - head.size() - 1) {
      return DataLossErrorBuilder()
             << "not `NAME SIZE` and that many bytes: " << head;
    }
    text.remove_prefix(head.size() + 1);
    files[std::string(head.substr(0, space))] = text.substr(0, size);
    text.remove_prefix(size);
  }
  return files;
}

}  // namespace dcfs

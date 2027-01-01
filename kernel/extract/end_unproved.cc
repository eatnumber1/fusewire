// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/end_unproved.h"

#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "kernel/extract/kernel_functions.h"

namespace dcfs {
namespace {

constexpr auto kDoes =
    std::to_array<std::pair<std::string_view, Handling>>({
        {"makes", Handling::kMakes},
        {"reads", Handling::kReads},
        {"frees", Handling::kFrees},
    });

// What a line has.
constexpr size_t kName = 0;
constexpr size_t kDoesIt = 1;
constexpr size_t kHeader = 2;
constexpr size_t kType = 3;
constexpr size_t kProof = 4;
constexpr size_t kFields = 5;

}  // namespace

absl::StatusOr<UnprovedFacts> ParseUnproved(std::string_view list) {
  UnprovedFacts facts{.text = std::make_unique<const std::string>(list)};
  for (std::string_view line : absl::StrSplit(*facts.text, '\n')) {
    if (line.empty() || line.starts_with('#')) {
      continue;
    }
    std::vector<std::string_view> fields = absl::StrSplit(line, " | ");
    if (fields.size() != kFields || fields[kProof].empty()) {
      return InvalidArgumentErrorBuilder() << "no unproved fact: " << line;
    }
    KernelFunction function = {.name = fields[kName],
                               .header = fields[kHeader],
                               .type = fields[kType],
                               .does = Handling::kReads,
                               .clause = "is taken to, without a proof"};
    std::string_view does = fields[kDoesIt];
    unsigned argument = 0;
    if (const auto *known = absl::c_find_if(
            kDoes, [&](const auto &each) { return each.first == does; });
        known != kDoes.end()) {
      function.does = known->second;
      facts.functions.push_back(function);
    } else if (does == "takes-alone") {
      facts.takes_alone.push_back(function);
    } else if (absl::ConsumePrefix(&does, "at-most ") &&
               absl::SimpleAtoi(does, &argument)) {
      facts.at_most.emplace_back(function, argument);
    } else {
      return InvalidArgumentErrorBuilder() << "what does it do: " << line;
    }
  }
  return facts;
}

}  // namespace dcfs

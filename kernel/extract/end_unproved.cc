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

// Those of a line: NAME, DOES, HEADER, TYPE and the proof, as ParseUnproved
// says.
constexpr size_t kFields = 5;

}  // namespace

absl::StatusOr<UnprovedFacts> ParseUnproved(std::string_view list) {
  UnprovedFacts facts{.text = std::make_unique<const std::string>(list)};
  for (std::string_view line : absl::StrSplit(*facts.text, '\n')) {
    if (line.empty() || line.starts_with('#')) {
      continue;
    }
    std::vector<std::string_view> fields = absl::StrSplit(line, " | ");
    if (fields.size() != kFields || fields.back().empty()) {
      return InvalidArgumentErrorBuilder() << "no unproved fact: " << line;
    }
    auto field = fields.begin();
    std::string_view name = *field++;
    std::string_view does = *field++;
    std::string_view header = *field++;
    KernelFunction function = {.name = name,
                               .header = header,
                               .type = *field,
                               .does = Handling::kReads,
                               .clause = "is taken to, without a proof"};
    unsigned argument = 0;
    if (const auto *known = absl::c_find_if(
            kDoes, [&](const auto &each) { return each.first == does; });
        known != kDoes.end()) {
      function.does = known->second;
      facts.functions.push_back(function);
    } else if (does == "takes-alone") {
      facts.takes_alone.push_back(function);
    } else if (does == "keeps-to-part") {
      facts.keeps_to_part.push_back(function);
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

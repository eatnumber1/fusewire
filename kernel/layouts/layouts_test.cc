// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Every struct of the kernel's FUSE header has one layout on every
// architecture: each field has a type of a fixed width, aligned to that or
// less in every ABI of Linux, and starts where the one before it ends. If this
// fails, a server has to know its own architecture's layout.
//
// No proof: bedrock/proof reads the bitcode of one target, where the sizes and
// offsets are numbers already and a type's name is gone.
#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_environment.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace fusewire {
namespace {

using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::IsSupersetOf;
using ::testing::Not;

constexpr std::string_view kPlanted = "planted";

std::string Read(std::string_view path) {
  absl::StatusOr<std::string> text = dcfs::ReadFileToString(path);
  EXPECT_THAT(text, absl_testing::IsOk());
  return text.ok() ? *std::move(text) : "";
}

struct Header {
  std::string text;
  // What Clang prints of its structs for i386 and for x86_64.
  std::string narrow;
  std::string wide;
};

// `text` before its first `=`, and after it.
std::pair<std::string, std::string> Cut(std::string_view text) {
  return absl::StrSplit(text, absl::MaxSplits('=', 1));
}

absl::btree_map<std::string, Header> ReadHeaders() {
  absl::btree_map<std::string, Header> headers;
  for (std::string_view entry :
       absl::StrSplit(dcfs::RequiredVariable("HEADERS"), ' ')) {
    auto [name, files] = Cut(entry);
    auto [text, layouts] = Cut(files);
    auto [narrow, wide] = Cut(layouts);
    headers[name] = {
        .text = Read(text), .narrow = Read(narrow), .wide = Read(wide)};
  }
  return headers;
}

// The structs that a header defines, by its text.
std::vector<std::string> StructsOf(std::string_view header) {
  std::vector<std::string> structs;
  for (std::string_view line : absl::StrSplit(header, '\n')) {
    if (absl::StartsWith(line, "struct ") && absl::ConsumeSuffix(&line, " {")) {
      structs.emplace_back(line);
    }
  }
  return structs;
}

// The conditions in a header's text, less its include guard and __KERNEL__.
std::vector<std::string> ConditionsOf(std::string_view header) {
  std::vector<std::string> conditions;
  for (std::string_view line : absl::StrSplit(header, '\n')) {
    std::string_view word = absl::StripAsciiWhitespace(line);
    if (!absl::ConsumePrefix(&word, "#")) continue;
    word = absl::StripLeadingAsciiWhitespace(word);
    if (!absl::StartsWith(word, "if") && !absl::StartsWith(word, "elif")) {
      continue;
    }
    if (word == "ifdef __KERNEL__" ||
        absl::StartsWith(word, "ifndef _LINUX_") ||
        absl::StartsWith(word, "ifndef FUSEWIRE_")) {
      continue;
    }
    conditions.emplace_back(word);
  }
  return conditions;
}

bool IsRecord(std::string_view what) {
  return absl::StartsWith(what, "struct ") || absl::StartsWith(what, "union ");
}

// The bytes of `type` where they are the same everywhere: an integer of a fixed
// width, a char, or an array of these. One without a length has none.
std::optional<size_t> FixedSize(std::string_view type) {
  static constexpr std::pair<std::string_view, size_t> kWidths[] = {
      {"char", 1},     {"int8_t", 1},   {"uint8_t", 1},
      {"int16_t", 2},  {"uint16_t", 2}, {"int32_t", 4},
      {"uint32_t", 4}, {"int64_t", 8},  {"uint64_t", 8}};
  size_t count = 1;
  size_t bracket = type.find('[');
  if (bracket != std::string_view::npos) {
    std::string_view length = type.substr(bracket + 1);
    if (!absl::ConsumeSuffix(&length, "]")) return std::nullopt;
    count = 0;
    if (!length.empty() && !absl::SimpleAtoi(length, &count)) {
      return std::nullopt;
    }
    type = type.substr(0, bracket);
  }
  for (const auto &[name, width] : kWidths) {
    if (type == name) return width * count;
  }
  return std::nullopt;
}

// One struct or union, read line by line as Clang prints it:
//
//          8 | struct NAME
//          8 |   TYPE FIELD
//            | [sizeof=N, ...
//
// The fields of a field are below it, further to the right, and Clang prints
// the type of that field as a record of its own too. So the holes looked for
// here are those between the fields of this one.
class Record {
 public:
  explicit Record(std::string_view name)
      : name_(name), is_union_(absl::StartsWith(name, "union ")) {}

  void AddField(std::string_view offset, std::string_view line) {
    absl::StrAppend(&layout_, offset, line, "\n");
    std::string_view what = absl::StripLeadingAsciiWhitespace(line);
    bool direct = line.size() - what.size() == kFieldIndent;
    size_t start = 0;
    if (!absl::SimpleAtoi(offset, &start)) {
      Problem(what, "is a bit-field");
      return;
    }
    if (direct && start != (is_union_ ? 0 : end_)) {
      Problem(what, "has a hole before it");
    }
    // The fields of a record follow, but not those behind a pointer.
    if (IsRecord(what) && !absl::StrContains(what, '*')) return;
    std::string_view type = what.substr(0, what.rfind(' '));
    std::optional<size_t> size = FixedSize(type);
    if (!size.has_value()) {
      Problem(what, "has a type of no fixed width");
      return;
    }
    end_ = std::max(end_, start + *size);
  }

  // `line` is from "[sizeof=" on.
  std::vector<std::string> End(std::string_view line) {
    size_t size = 0;
    absl::ConsumePrefix(&line, "[sizeof=");
    if (!absl::SimpleAtoi(line.substr(0, line.find(',')), &size)) {
      Problem(line, "is no size");
    }
    absl::StrAppend(&layout_, size);
    if (problems_.empty() && size != end_) {
      Problem("the end", "has a hole before it");
    }
    return std::move(problems_);
  }

  const std::string &name() const { return name_; }
  // Its fields and its size, as text.
  const std::string &layout() const { return layout_; }

 private:
  static constexpr size_t kFieldIndent = 3;

  void Problem(std::string_view what, std::string_view problem) {
    problems_.push_back(absl::StrCat(name_, ": ", what, " ", problem));
  }

  std::string name_;
  std::string layout_;
  bool is_union_;
  // Where the fields so far end.
  size_t end_ = 0;
  std::vector<std::string> problems_;
};

struct Checked {
  // Each struct's fields and size.
  absl::btree_map<std::string, std::string> structs;
  std::vector<std::string> problems;
};

Checked Check(std::string_view layouts) {
  Checked checked;
  std::optional<Record> record;
  for (std::string_view text : absl::StrSplit(layouts, '\n')) {
    std::pair<std::string_view, std::string_view> line =
        absl::StrSplit(text, absl::MaxSplits('|', 1));
    std::string_view offset = absl::StripAsciiWhitespace(line.first);
    std::string_view what = absl::StripAsciiWhitespace(line.second);
    if (!record.has_value()) {
      if (IsRecord(what)) record.emplace(what);
    } else if (absl::StartsWith(what, "[sizeof=")) {
      // Clang's own, such as its va_list, are not of the header.
      if (!absl::StartsWith(record->name(), "struct __")) {
        for (std::string &problem : record->End(what)) {
          checked.problems.push_back(std::move(problem));
        }
        checked.structs[record->name()] = record->layout();
      }
      record.reset();
    } else {
      record->AddField(offset, absl::StripTrailingAsciiWhitespace(line.second));
    }
  }
  return checked;
}

// All that an architecture could change in a header.
std::vector<std::string> ProblemsOf(const Header &header) {
  Checked wide = Check(header.wide);
  Checked narrow = Check(header.narrow);
  std::vector<std::string> problems = std::move(wide.problems);
  for (const auto &[name, layout] : wide.structs) {
    if (narrow.structs[name] != layout) {
      problems.push_back(absl::StrCat(name, " differs on i386"));
    }
  }
  for (std::string_view condition : ConditionsOf(header.text)) {
    problems.push_back(absl::StrCat("a condition: ", condition));
  }
  return problems;
}

TEST(LayoutsTest, TheProtocolHasOneLayoutOnEveryArchitecture) {
  for (const auto &[name, header] : ReadHeaders()) {
    if (name == kPlanted) continue;
    EXPECT_THAT(ProblemsOf(header), IsEmpty()) << name;
  }
}

TEST(LayoutsTest, EveryStructOfAHeaderIsChecked) {
  for (const auto &[name, header] : ReadHeaders()) {
    std::vector<std::string> names;
    for (const auto &[found, layout] : Check(header.wide).structs) {
      names.push_back(found);
    }
    std::vector<std::string> structs = StructsOf(header.text);
    EXPECT_THAT(structs, Not(IsEmpty())) << name;
    EXPECT_THAT(names, IsSupersetOf(structs)) << name;
  }
}

TEST(LayoutsTest, WhatAnArchitectureCouldChangeIsFound) {
  EXPECT_THAT(
      ProblemsOf(ReadHeaders()[std::string(kPlanted)]),
      ElementsAre(
          HasSubstr("planted_long: unsigned long value has a type"),
          HasSubstr("): unsigned long value has a type"),
          HasSubstr("planted_long_in_union: unsigned long value has a type"),
          HasSubstr("planted_pointer: char * value has a type"),
          HasSubstr("): struct planted_pointer * value has a type"),
          HasSubstr("in_union: struct planted_pointer * value has a type"),
          HasSubstr("planted_hole: uint64_t second has a hole"),
          HasSubstr("planted_tail: the end has a hole"),
          HasSubstr("): uint32_t second has a hole"),
          HasSubstr("planted_bits: uint32_t first is a bit-field"),
          HasSubstr("planted_bits: uint32_t second is a bit-field"),
          "struct planted_hole differs on i386",
          "struct planted_length differs on i386",
          "struct planted_long differs on i386",
          "struct planted_pointer differs on i386",
          "struct planted_tail differs on i386",
          "a condition: ifdef __sparc__"));
}

}  // namespace
}  // namespace fusewire

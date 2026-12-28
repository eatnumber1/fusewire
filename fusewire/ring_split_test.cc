// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// How a request is split on the ring, for every request that the kernel's
// source gives. The kernel copies the first argument to `op_in`, without
// comparing its size with the field's, and the others to the payload: the
// table's `ring` rows have that. So a first argument must be a struct that fits
// there: were it a string, a server that reads the payload
// alone would lose it. Environment: TABLE (kernel/extract/table.txt).
#include <linux/fuse.h>

#include <array>
#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_environment.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/releases.h"

namespace fusewire {
namespace {

constexpr size_t kOpInSize = sizeof(fuse_uring_req_header::op_in);
// The first release with a ring.
constexpr dcfs::Release kFirstRing = {.version = 6, .minor = 14};
constexpr int kFewestRows = 50;

// The distinct tables of the file, at least one.
std::vector<dcfs::ReleaseTable> Tables() {
  absl::StatusOr<std::string> file =
      bedrock::ReadFileToString(dcfs::RequiredVariable("TABLE"));
  EXPECT_THAT(file, absl_testing::IsOk());
  absl::StatusOr<std::vector<dcfs::ReleaseTable>> tables =
      dcfs::SplitTables(file.ok() ? *file : "");
  EXPECT_THAT(tables,
              absl_testing::IsOkAndHolds(testing::Not(testing::IsEmpty())));
  return tables.ok() ? *std::move(tables) : std::vector<dcfs::ReleaseTable>();
}

// Those of the kernels that have a ring.
std::vector<dcfs::ReleaseTable> TablesWithARing() {
  std::vector<dcfs::ReleaseTable> tables = Tables();
  std::erase_if(tables, [](const dcfs::ReleaseTable &table) {
    return table.releases.front() < kFirstRing;
  });
  EXPECT_THAT(tables, testing::Not(testing::IsEmpty()));
  return tables;
}

// Whether the kernel puts the first argument of `in`, a row's arguments, whole
// into `op_in`: `-` is no argument, `N[text]` is a struct of N bytes.
bool FirstFitsOpIn(std::string_view in) {
  if (in == "-") return true;
  std::vector<std::string_view> size =
      absl::StrSplit(in, absl::MaxSplits('[', 1));
  size_t bytes = 0;
  return size.size() == 2 && absl::SimpleAtoi(size[0], &bytes) &&
         bytes <= kOpInSize;
}

TEST(RingSplitTest, ReadsTheFirstArgument) {
  EXPECT_TRUE(FirstFitsOpIn("-"));
  EXPECT_TRUE(FirstFitsOpIn("0[sizeof(struct fuse_zero_header)];cstr[name]"));
  EXPECT_TRUE(FirstFitsOpIn("128[sizeof(inarg)]"));
  EXPECT_FALSE(FirstFitsOpIn("129[sizeof(inarg)]"));
  EXPECT_FALSE(FirstFitsOpIn("cstr[name]"));
  EXPECT_FALSE(FirstFitsOpIn("bytes[len == arg0.fuse_write_in.size]"));
}

// The value of the field ` | in=` of a derived row, or nothing.
std::string_view InOf(std::string_view row) {
  std::vector<std::string_view> parts =
      absl::StrSplit(row, absl::MaxSplits(" | in=", 1));
  if (parts.size() != 2) return "";
  std::vector<std::string_view> in =
      absl::StrSplit(parts[1], absl::MaxSplits(" | ", 1));
  return in[0];
}

// DecodeRingRequest reads the header from in_out, the struct from op_in and the
// rest from the payload.
TEST(RingSplitTest, EachPartIsWhereTheDecoderReadsIt) {
  for (const dcfs::ReleaseTable &table : TablesWithARing()) {
    std::vector<std::string_view> rings;
    absl::c_copy_if(
        table.rows, std::back_inserter(rings),
        [](std::string_view row) { return absl::StartsWith(row, "ring fs/"); });
    EXPECT_THAT(
        rings,
        testing::ElementsAre(testing::HasSubstr(
            " | in_out=in.h | op_in=in_args[0], where it has a size | "
            "payload=in_args[1] and on, the last by pages with in_pages | "
            "ring_ent_in_out=commit_id:in.h.unique,flags:0 | ")))
        << dcfs::Name(table.releases.front());
  }
}

// What the ring's rows and those of /dev/fuse say is copied is copied whole.
TEST(RingSplitTest, EachCopyIsOfAllThatItIsToldTo) {
  // What copies some bytes, those of a page and those of a request's pages; the
  // last two are of pages in the older kernels, and of folios since.
  constexpr auto kCopiers =
      std::to_array<std::pair<std::string_view, std::string_view>>(
          {{"fuse_copy_one | ", "fuse_copy_one | "},
           {"fuse_copy_folio | ", "fuse_copy_page | "},
           {"fuse_copy_folios | ", "fuse_copy_pages | "},
           {"fuse_copy_args | ", "fuse_copy_args | "}});
  for (const dcfs::ReleaseTable &table : Tables()) {
    for (const auto &[name, other] : kCopiers) {
      auto is_whole = [&](std::string_view row) {
        return absl::ConsumePrefix(&row, "whole fs/fuse/dev.c:") &&
               (absl::StartsWith(row, name) || absl::StartsWith(row, other));
      };
      EXPECT_EQ(absl::c_count_if(table.rows, is_whole), 1)
          << name << " of " << dcfs::Name(table.releases.front());
    }
  }
}

// A read of /dev/fuse gives all of a request, as decode.h takes it: the header,
// and each argument right after the one before.
TEST(RingSplitTest, AReadGivesAllOfARequest) {
  for (const dcfs::ReleaseTable &table : Tables()) {
    EXPECT_THAT(table.rows,
                testing::Contains(
                    "read fs/fuse/dev.c:fuse_dev_do_read | in.h | in_args, "
                    "in order, the last by pages with in_pages | returns "
                    "in.h.len, or fails"))
        << dcfs::Name(table.releases.front());
  }
}

TEST(RingSplitTest, EveryFirstArgumentIsAStructThatFitsOpIn) {
  for (const dcfs::ReleaseTable &table : TablesWithARing()) {
    int checked = 0;
    for (std::string_view row : table.rows) {
      if (!absl::StrContains(row, " derived | ")) {
        continue;
      }
      ++checked;
      // The row of fuse_file_put's arguments as OPEN's answer leaves them,
      // before a RELEASE is stored there: it gives no size. RELEASE has its own
      // rows.
      if (absl::StrContains(row,
                            " | opcode=any[fuse_open_out.open_flags] | ")) {
        continue;
      }
      EXPECT_TRUE(FirstFitsOpIn(InOf(row))) << row;
    }
    EXPECT_GT(checked, kFewestRows) << dcfs::Name(table.releases.front());
  }
}

}  // namespace
}  // namespace fusewire

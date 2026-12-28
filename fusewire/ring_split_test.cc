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
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_environment.h"
#include "gtest/gtest.h"

namespace fusewire {
namespace {

constexpr size_t kOpInSize = sizeof(fuse_uring_req_header::op_in);
// The kernels before 6.14 have no ring.
constexpr std::string_view kNoRing = "6.12.";
constexpr int kFewestRows = 50;
// The kernels of the table that have a ring: 6.18 and 7.3.
constexpr int kRings = 2;
constexpr int kKernels = 3;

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
  absl::StatusOr<std::string> table =
      bedrock::ReadFileToString(dcfs::RequiredVariable("TABLE"));
  ASSERT_TRUE(table.ok()) << table.status();
  int rings = 0;
  for (std::string_view row : absl::StrSplit(*table, '\n')) {
    if (absl::StartsWith(row, "#") || !absl::StrContains(row, " ring fs/")) {
      continue;
    }
    ++rings;
    EXPECT_TRUE(absl::StrContains(
        row,
        " | in_out=in.h | op_in=in_args[0], where it has a size | "
        "payload=in_args[1] and on, the last by pages with in_pages | "
        "ring_ent_in_out=commit_id:in.h.unique,flags:0 | "))
        << row;
  }
  EXPECT_EQ(rings, kRings);
}

// What the ring's rows and those of /dev/fuse say is copied is copied whole.
TEST(RingSplitTest, EachCopyIsOfAllThatItIsToldTo) {
  absl::StatusOr<std::string> table =
      bedrock::ReadFileToString(dcfs::RequiredVariable("TABLE"));
  ASSERT_TRUE(table.ok()) << table.status();
  // What copies some bytes, those of a page and those of a request's pages; the
  // last two are of pages in 6.12, and of folios since.
  constexpr auto kCopiers =
      std::to_array<std::pair<std::string_view, std::string_view>>(
          {{"fuse_copy_one | ", "fuse_copy_one | "},
           {"fuse_copy_folio | ", "fuse_copy_page | "},
           {"fuse_copy_folios | ", "fuse_copy_pages | "},
           {"fuse_copy_args | ", "fuse_copy_args | "}});
  for (const auto &[name, other] : kCopiers) {
    int kernels = 0;
    for (std::string_view row : absl::StrSplit(*table, '\n')) {
      if (!absl::StartsWith(row, "#") &&
          absl::StrContains(row, " whole fs/fuse/dev.c:") &&
          (absl::StrContains(row, name) || absl::StrContains(row, other))) {
        ++kernels;
      }
    }
    EXPECT_EQ(kernels, kKernels) << name;
  }
}

// A read of /dev/fuse gives all of a request, as decode.h takes it: the header,
// and each argument right after the one before.
TEST(RingSplitTest, AReadGivesAllOfARequest) {
  absl::StatusOr<std::string> table =
      bedrock::ReadFileToString(dcfs::RequiredVariable("TABLE"));
  ASSERT_TRUE(table.ok()) << table.status();
  int kernels = 0;
  for (std::string_view row : absl::StrSplit(*table, '\n')) {
    if (!absl::StartsWith(row, "#") &&
        absl::EndsWith(row,
                       " read fs/fuse/dev.c:fuse_dev_do_read | in.h | in_args, "
                       "in order, the last by pages with in_pages | returns "
                       "in.h.len, or fails")) {
      ++kernels;
    }
  }
  EXPECT_EQ(kernels, kKernels);
}

TEST(RingSplitTest, EveryFirstArgumentIsAStructThatFitsOpIn) {
  absl::StatusOr<std::string> table =
      bedrock::ReadFileToString(dcfs::RequiredVariable("TABLE"));
  ASSERT_TRUE(table.ok()) << table.status();
  absl::btree_map<std::string, int> checked;  // rows, by kernel
  for (std::string_view row : absl::StrSplit(*table, '\n')) {
    if (absl::StartsWith(row, "#") || absl::StartsWith(row, kNoRing) ||
        !absl::StrContains(row, " derived | ")) {
      continue;
    }
    std::vector<std::string_view> kernel =
        absl::StrSplit(row, absl::MaxSplits(' ', 1));
    ++checked[std::string(kernel[0])];
    // The row of fuse_file_put's arguments as OPEN's answer leaves them, before
    // a RELEASE is stored there: it gives no size. RELEASE has its own rows.
    if (absl::StrContains(row, " | opcode=any[fuse_open_out.open_flags] | ")) {
      continue;
    }
    EXPECT_TRUE(FirstFitsOpIn(InOf(row))) << row;
  }
  // Each kernel of the table that has a ring, and not a handful of its rows.
  EXPECT_EQ(checked.size(), kRings);
  for (const auto &[kernel, rows] : checked) {
    EXPECT_GT(rows, kFewestRows) << kernel;
  }
}

}  // namespace
}  // namespace fusewire

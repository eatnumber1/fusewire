// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Who refuses where a row says that somebody may (refusers.h), of a small dev.c
// with each way to refuse.
#include "kernel/extract/refusers.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::testing::ElementsAre;

constexpr std::string_view kAborts = R"(
void fuse_chan_abort(int chan);
#define wait_event_killable(c) ({ int r = 0; if (!(c)) r = raw(); r; })
int raw(void);
void waits(void) {
  int err;
  err = wait_event_killable(raw());
  if (!err) return;
  fuse_chan_abort(1);
}
void unmount(void) { fuse_chan_abort(2); }
)";

// Of the pointers `args.end` may be, three refuse: `first` by itself, `second`
// by what it calls, and `third` by another pointer. `again` only comes back to
// `args.end`, and nothing that refuses is stored where `calm` calls.
constexpr std::string_view kPointers = R"(
struct inode;
struct conn { int conn_error; };
struct args {
  void (*end)(struct args *args);
  int (*other)(int n);
  long (*quiet)(int n);
};
void fuse_make_bad(struct inode *inode);
void fails(struct conn *fc) { fc->conn_error = 1; }
void first(struct args *args) { fuse_make_bad(0); }
void second(struct args *args) { fails(0); }
void third(struct args *args) { args->other(1); }
void again(struct args *args) { args->end(args); }
void calm(struct args *args) { args->quiet(1); }
void (*ends[])(struct args *args) = { first, second, third, again, calm };
int a(int n) { fuse_make_bad(0); return 1; }
int b(int n) { return 2; }
int c(int n) { return 3; }
int d(int n) { return 4; }
int e(int n) { return 5; }
int (*others[])(int n) = { a, b, c, d, e };
)";

// What `code` gives where the other rows are `rows`.
std::vector<std::string> RowsOf(std::string_view code,
                                const std::vector<std::string> &rows) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(absl::StrCat("# 1 \"fs/fuse/dev.c\"\n", code), {"-std=gnu11"},
                "fs/fuse/dev.c");
  EXPECT_THAT(unit, IsOk());
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  return RefusersRows("k", contexts, "", rows);
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RefusersTest, EachThatRefusesIsNamed) {
  EXPECT_THAT(
      RowsOf(kPointers, {}),
      ElementsAre(
          "k refusers may be bad | fs/fuse/dev.c:a, fs/fuse/dev.c:first",
          "k refusers may have an error | fs/fuse/dev.c:fails",
          "k refusers what args.end calls may refuse too | "
          "fs/fuse/dev.c:first, fs/fuse/dev.c:second, fs/fuse/dev.c:third | "
          "not fs/fuse/dev.c:again, fs/fuse/dev.c:calm",
          "k refusers what args.other calls may refuse too | fs/fuse/dev.c:a | "
          "not fs/fuse/dev.c:b, fs/fuse/dev.c:c, fs/fuse/dev.c:d, "
          "fs/fuse/dev.c:e"));
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RefusersTest, AMayThatNobodyIsFoundForIsNotDerived) {
  EXPECT_THAT(
      RowsOf(kAborts,
             {"k fs/fuse/dev.c:f reply#1 if `n` | then goes on, and `inode` "
              "may be bad, and the connection may be aborted | else goes on",
              "k fs/fuse/dev.c:f refusals | by=- | else what args.end calls "
              "may refuse too | else the connection may have an error",
              "k fs/fuse/dev.c:g refusals | by=- | else none"}),
      ElementsAre("k refusers may be bad not derived: no function of fs/fuse "
                  "does",
                  "k refusers may have an error not derived: no function of "
                  "fs/fuse does",
                  "k refusers what args.end calls may refuse too not derived: "
                  "no function of fs/fuse does",
                  "k refusers may be aborted | fs/fuse/dev.c:unmount, "
                  "fs/fuse/dev.c:waits"));
}

}  // namespace
}  // namespace dcfs

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which functions a person must have read before a row of an object that a
// count sends is ruled out (counts.h), on file.c's own count and near misses.
#include "kernel/extract/counts.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/read_functions.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::EndsWith;
using ::testing::HasSubstr;

constexpr std::string_view kTypes = R"(
typedef struct { int refs; } refcount_t;
_Bool refcount_dec_and_test(refcount_t *r);
void refcount_inc(refcount_t *r);
void refcount_set(refcount_t *r, int n);
void send(void *args);
struct fuse_file { refcount_t count; refcount_t other; void *args; };
struct fuse_sync_bucket { refcount_t count; };
)";

constexpr std::string_view kPut = R"(
static void fuse_file_put(struct fuse_file *ff) {
  if (refcount_dec_and_test(&ff->count)) { send(ff->args); }
}
)";

constexpr std::string_view kOthers = R"(
struct fuse_file *fuse_file_get(struct fuse_file *ff) {
  refcount_inc(&ff->count);
  return ff;
}
void fuse_release(struct fuse_file *ff) { fuse_file_put(ff); }
void of_no_count(struct fuse_file *ff, struct fuse_sync_bucket *bucket) {
  refcount_inc(&ff->other);
  refcount_inc(&bucket->count);
}
)";

constexpr std::string_view kUnfilled =
    "k fs/fuse/file.c:fuse_file_put#1 derived | via=x | opcode=0[never stored]";

// What `rows` become for a file.c of `code` in which a person read `sources`,
// and another file of `other`.
absl::StatusOr<std::vector<std::string>> CountedIn(
    std::string_view code, std::vector<std::string> sources,
    std::vector<std::string> rows = {std::string(kUnfilled)},
    std::string_view other = "") {
  std::vector<std::unique_ptr<clang::ASTUnit>> units;
  std::vector<clang::ASTContext *> contexts;
  for (const auto &[text, file] :
       {std::pair(code, std::string("/src/fs/fuse/file.c")),
        std::pair(other, std::string("/src/fs/fuse/other.c"))}) {
    absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
        ParseUnit(absl::StrCat(kTypes, text), {"-std=gnu11"}, file);
    if (!unit.ok()) {
      return unit.status();
    }
    contexts.push_back(&(*unit)->getASTContext());
    units.push_back(*std::move(unit));
  }
  return Counted("k", contexts, "/src",
                 {{"fuse_file_put",
                   {.does = ReadFunction::Does::kCounted,
                    .words = "each has its own",
                    .sources = std::move(sources)}}},
                 std::move(rows));
}

std::vector<std::string> AllRead() {
  return {"fs/fuse/file.c:fuse_file_put", "fs/fuse/file.c:fuse_file_get",
          "fs/fuse/file.c:fuse_release?"};
}

auto Unread(std::string_view names) {
  return StatusIs(absl::StatusCode::kFailedPrecondition,
                  AllOf(HasSubstr("nobody has read"),
                        EndsWith(absl::StrCat("line: ", names))));
}

TEST(CountsTest, WhatACountSendsUnfilledIsNeverSentOnceItIsRead) {
  constexpr std::string_view kFilled =
      "k fs/fuse/file.c:fuse_file_put#1 derived | via=x | op=18[FUSE_RELEASE]";
  constexpr std::string_view kAnothers =
      "k fs/fuse/file.c:fuse_file_put_all#1 derived | opcode=0[never stored]";
  EXPECT_THAT(CountedIn(absl::StrCat(kPut, kOthers), AllRead(),
                        {std::string(kUnfilled), std::string(kFilled),
                         std::string(kAnothers)}),
              IsOkAndHolds(ElementsAre(
                  absl::StrCat(kUnfilled, " | unsent=fuse_file_put"), kFilled,
                  kAnothers,
                  "k counted fuse_file_put | fs/fuse/file.c:fuse_file_put "
                  "fs/fuse/file.c:fuse_file_get fs/fuse/file.c:fuse_release? | "
                  "each has its own")));
}

TEST(CountsTest, WhoeverHasToDoWithTheCountMustBeRead) {
  std::string code = absl::StrCat(kPut, kOthers);
  EXPECT_THAT(CountedIn(code, {}), Unread("fs/fuse/file.c:fuse_file_get "
                                          "fs/fuse/file.c:fuse_file_put "
                                          "fs/fuse/file.c:fuse_release"));
  // One more that drops a reference, by a call, by a pointer or by itself.
  for (std::string_view one_more :
       {"void more(struct fuse_file *ff) { fuse_file_put(ff); }",
        "void *more(void) { return fuse_file_put; }",
        "void more(struct fuse_file *ff) { refcount_set(&ff->count, 0); }"}) {
    EXPECT_THAT(CountedIn(absl::StrCat(code, one_more), AllRead()),
                Unread("fs/fuse/file.c:more"))
        << one_more;
  }
  // In another file, which has its own declaration of it.
  EXPECT_THAT(
      CountedIn(code, AllRead(), {std::string(kUnfilled)},
                "struct fuse_file *fuse_file_get(struct fuse_file *ff);"
                "void more(struct fuse_file *ff) { fuse_file_get(ff); }"),
      Unread("fs/fuse/other.c:more"));
}

// fuse_writepage_free's callers: a call of what drops a reference is one more
// drop, however many calls lead to it.
TEST(CountsTest, WhoeverLeadsToTheCountMustBeRead) {
  std::string code = absl::StrCat(kPut, kOthers, R"(
void closes(struct fuse_file *ff) { fuse_release(ff); }
void closes_all(struct fuse_file *ff) { closes(ff); }
)");
  EXPECT_THAT(CountedIn(code, AllRead()),
              Unread("fs/fuse/file.c:closes fs/fuse/file.c:closes_all"));
  // One whose call changes no reference of the caller's ends that.
  std::vector<std::string> settled = AllRead();
  settled.emplace_back("fs/fuse/file.c:closes=");
  EXPECT_THAT(CountedIn(code, settled), absl_testing::IsOk());
  settled.back() = "fs/fuse/file.c:closes?=";
  EXPECT_THAT(CountedIn(code, settled), absl_testing::IsOk());
  settled.back() = "fs/fuse/file.c:closes";
  EXPECT_THAT(CountedIn(code, settled), Unread("fs/fuse/file.c:closes_all"));
}

TEST(CountsTest, ATableThatLeadsToTheCountMustBeRead) {
  std::string code = absl::StrCat(kPut, kOthers, R"(
struct ops { void (*release)(struct fuse_file *ff); };
struct ops table = { .release = fuse_release };
)");
  EXPECT_THAT(CountedIn(code, AllRead()), Unread("fs/fuse/file.c:table"));
  std::vector<std::string> read = AllRead();
  read.emplace_back("fs/fuse/file.c:table");
  EXPECT_THAT(CountedIn(code, read), absl_testing::IsOk());
  // EXPORT_SYMBOL's.
  EXPECT_THAT(CountedIn(absl::StrCat(kPut, kOthers,
                                     "static void *__attribute__((used, "
                                     "section(\".discard.addressable\"))) "
                                     "exported = fuse_file_get;"),
                        AllRead()),
              absl_testing::IsOk());
}

TEST(CountsTest, WhatIsSentWhateverTheCountIsIsNotRuledOut) {
  for (std::string_view body :
       {"", "send(ff->args);",
        "if (refcount_dec_and_test(&ff->count)) { } send(ff->args);",
        "if (refcount_dec_and_test(&ff->count)) { } else send(ff->args);",
        "if (ff->args) send(ff->args);",
        "if (other(&ff->count)) send(ff->args);",
        "if (refcount_dec_and_test(all + 1)) send(ff->args);",
        "if (refcount_dec_and_test(all)) send(ff->args);",
        "if (refcount_dec_and_test(&all[0])) send(ff->args);"}) {
    EXPECT_THAT(
        CountedIn(absl::StrCat("_Bool other(refcount_t *r); refcount_t all[1];"
                               "void fuse_file_put(struct fuse_file *ff) {",
                               body, "}"),
                  AllRead()),
        StatusIs(absl::StatusCode::kFailedPrecondition,
                 HasSubstr("is not `if (refcount_dec_and_test(")))
        << body;
  }
}

TEST(CountsTest, AReadingWithNothingToRuleOutIsDropped) {
  EXPECT_THAT(CountedIn(absl::StrCat(kPut, kOthers), AllRead(), {}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("sends nothing unfilled")));
  EXPECT_THAT(CountedIn("", AllRead()),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("sends nothing unfilled")));
}

}  // namespace
}  // namespace dcfs

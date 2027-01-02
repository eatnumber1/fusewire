// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What becomes of the rows of an object that a count sends (counts.h). Whether
// its references are followed is references_test.cc's.
#include "kernel/extract/counts.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"

namespace dcfs {
namespace {

using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;

constexpr std::string_view kTypes = R"(
# 1 "/src/include/linux/types.h"
typedef _Bool bool;
typedef unsigned long size_t;
typedef unsigned int gfp_t;
# 1 "/src/include/linux/refcount.h"
typedef struct { int refs; } refcount_t;
bool refcount_dec_and_test(refcount_t *r);
void refcount_inc(refcount_t *r);
void refcount_set(refcount_t *r, int n);
# 1 "/src/include/linux/slab.h"
void *kzalloc_noprof(size_t size, gfp_t flags);
void kfree(const void *p);
# 1 "/src/fs/fuse/file.c"
void send(void *args);
struct fuse_args { int opcode; };
struct fuse_file { refcount_t count; struct fuse_args *args; int fh; };
struct holder { struct fuse_file *ff; };
)";

constexpr std::string_view kPut = R"(
static void fuse_file_put(struct fuse_file *ff) {
  if (refcount_dec_and_test(&ff->count)) { send(ff->args); }
}
)";

// Each has its own reference.
constexpr std::string_view kUse = R"(
void use(struct fuse_file *ff) {
  refcount_inc(&ff->count);
  fuse_file_put(ff);
}
)";

constexpr std::string_view kHeld = R"(
void release(struct holder *holder) {
  fuse_file_put(holder->ff);
  kfree(holder);
}
)";

constexpr std::string_view kUnfilled =
    "k fs/fuse/file.c:fuse_file_put#1 derived | via=x | opcode=0[never stored]";

// What `rows` become for a file.c of `code`.
std::vector<std::string> CountedIn(std::string_view code,
                                   std::vector<std::string> rows = {
                                       std::string(kUnfilled)}) {
  std::unique_ptr<clang::ASTUnit> unit =
      ParseUnit(absl::StrCat(kTypes, code), {"-std=gnu11"},
                "/src/fs/fuse/file.c")
          .value();
  std::vector<clang::ASTContext *> contexts = {&unit->getASTContext()};
  return Counted("k", contexts, /*callers=*/{}, "/src", std::move(rows));
}

TEST(CountsTest, WhatACountSendsUnfilledIsNeverSent) {
  constexpr std::string_view kFilled =
      "k fs/fuse/file.c:fuse_file_put#1 derived | via=x | op=18[FUSE_RELEASE]";
  constexpr std::string_view kAnothers =
      "k fs/fuse/file.c:fuse_file_put_all#1 derived | opcode=0[never stored]";
  std::string unsent = absl::StrCat(kUnfilled, " | unsent=fuse_file_put");
  EXPECT_THAT(CountedIn(absl::StrCat(kPut, kUse),
                        {std::string(kUnfilled), std::string(kFilled),
                         std::string(kAnothers)}),
              ElementsAre(unsent, kFilled, kAnothers,
                          "k counted fs/fuse/file.c:fuse_file_put | "
                          "count=fuse_file.count | held in=-"));
  EXPECT_THAT(CountedIn(absl::StrCat(kPut, kUse, kHeld)),
              ElementsAre(unsent,
                          "k counted fs/fuse/file.c:fuse_file_put | "
                          "count=fuse_file.count | held in=holder.ff"));
}

TEST(CountsTest, WhatIsNotShownIsARefusal) {
  EXPECT_THAT(
      CountedIn(absl::StrCat(
          kPut, "void more(struct fuse_file *ff) { fuse_file_put(ff); }")),
      ElementsAre(kUnfilled,
                  "k fs/fuse/file.c:fuse_file_put not derived: the references "
                  "fuse_file.count counts: fs/fuse/file.c:fuse_file_put: it "
                  "drops a reference that was not taken for it"));
}

// A handle that is read is sent, and who sends it has to wait.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(CountsTest, WhoWaitsForARequestWithAHandleIsAsked) {
  EXPECT_THAT(CountedIn(absl::StrCat(
                  kPut, "int more(struct fuse_file *ff) { return ff->fh; }")),
              Contains(HasSubstr("; __fuse_request_send is not read; ")));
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
                               body, "}")),
        ElementsAre(kUnfilled))
        << body;
  }
}

// No proof: it is a comparison of lines of text. None tried.
TEST(CountsTest, WhatAFailedSendDoesIsAskedOfItsRow) {
  constexpr std::string_view kCounted =
      "k counted fs/fuse/file.c:fuse_file_put | count=fuse_file.count";
  constexpr std::string_view kSend =
      "k end fs/fuse/dev.c:fuse_simple_background";
  constexpr std::string_view kNever = " | at most once; never when it fails";
  EXPECT_THAT(
      SendsNotShown("k", std::vector<std::string>{std::string(kCounted),
                                                  absl::StrCat(kSend, kNever)}),
      ElementsAre());
  EXPECT_THAT(SendsNotShown("k", {}), ElementsAre());
  for (const std::string &other :
       {absl::StrCat(kSend,
                     " | at most once; may run when it returns an error"),
        absl::StrCat("k end fs/fuse/dev.c:fuse_chan_send_bg", kNever),
        absl::StrCat("j end fs/fuse/dev.c:fuse_simple_background", kNever)}) {
    EXPECT_THAT(
        SendsNotShown("k",
                      std::vector<std::string>{std::string(kCounted), other}),
        ElementsAre("k fs/fuse/file.c:fuse_file_put not derived: the "
                    "references it counts: that fuse_simple_background never "
                    "runs `end` where it fails is not derived"))
        << other;
  }
}

TEST(CountsTest, WithNothingUnfilledThereIsNothingToFollow) {
  EXPECT_THAT(CountedIn(kPut, {}), ElementsAre());
}

}  // namespace
}  // namespace dcfs

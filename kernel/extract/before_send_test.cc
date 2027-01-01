// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a function returns before it sends its request (before_send.h), of a
// small file.c with the shapes of the kernels' own.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
#include "kernel/extract/before_send.h"

#include <linux/fuse.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/opcodes.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::UnorderedElementsAre;

constexpr std::string_view kTypes = R"(
# 1 "/arch/any/include/asm/page.h"
#define PAGE_SIZE 4096
# 1 "fs/fuse/file.c"
struct list_head { struct list_head *next; };
struct fuse_req { struct list_head list; int late; };
struct fuse_iqueue;
struct fuse_iqueue_ops {
  void (*send_req)(struct fuse_iqueue *fiq, struct fuse_req *req);
  void (*send_forget)(struct fuse_iqueue *fiq, struct fuse_req *req);
};
struct fuse_iqueue { const struct fuse_iqueue_ops *ops; };
extern struct fuse_iqueue *fiq;
extern struct list_head bg;
struct fuse_req *get_req(void);
void list_add_tail(struct list_head *a, struct list_head *b);
int write_inode_now(int inode);
int bad(int inode);
int no_flush(void);
int connected(void);
)";

constexpr std::string_view kSenders = R"(
static int queue(struct fuse_req *req) {
  if (!connected()) return 0;
  list_add_tail(&req->list, &bg);
  return 1;
}
static void forget(struct fuse_req *req) {
  fiq->ops->send_forget(fiq, req);
}
int fuse_simple_request(int opcode) {
  struct fuse_req *req = get_req();
  if (!req) return -4;
  if (req->late) return queue(req) ? 0 : -107;
  if (opcode == 2) forget(req);
  fiq->ops->send_req(fiq, req);
  return 0;
}
)";

// The rows of `code`, whose requests are `requests`, each without its KERNEL
// and its file.
absl::StatusOr<std::vector<std::string>> RowsOf(
    std::string_view code, const std::vector<std::string> &requests) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit = ParseUnit(
      absl::StrCat(kTypes, kSenders, code), {"-std=gnu11"}, "fs/fuse/file.c");
  EXPECT_THAT(unit, absl_testing::IsOk());
  std::vector<clang::ASTContext *> units = {&(*unit)->getASTContext()};
  std::vector<Opcode> opcodes = {
      {.name = "FUSE_FLUSH", .value = FUSE_FLUSH},
      {.name = "FUSE_RENAME", .value = FUSE_RENAME},
      {.name = "FUSE_RENAME2", .value = FUSE_RENAME2}};
  std::vector<std::string> rows;
  rows.reserve(requests.size());
  for (const std::string &request : requests) {
    rows.push_back(absl::StrCat("k fs/fuse/file.c:", request));
  }
  ASSIGN_OR_RETURN(std::vector<std::string> all,
                   BeforeSendRows("k", units, "", rows, opcodes));
  for (std::string &row : all) {
    row = absl::StrReplaceAll(row, {{"k fs/fuse/file.c:", ""}});
  }
  return all;
}

// The rows of `f`, which has `body`, and makes a FLUSH by the one call in it.
absl::StatusOr<std::vector<std::string>> RowsIn(std::string_view body) {
  ASSIGN_OR_RETURN(
      std::vector<std::string> all,
      RowsOf(absl::StrCat("int f(int inode, int n) { int err; ", body, " }"),
             {"f#1 derived | via=fuse_simple_request | op=25[FUSE_FLUSH]"}));
  std::vector<std::string> rows;
  for (std::string_view row : all) {
    if (absl::ConsumePrefix(&row, "f before FUSE_FLUSH | ")) {
      rows.emplace_back(row);
    }
  }
  return rows;
}

// Each way to leave has its row, and a path that has sent has none.
TEST(BeforeSendTest, EachSideThatCanSendNoMoreHasARow) {
  // file.c's fuse_flush: what another function returns is an answer of its own.
  EXPECT_THAT(RowsIn(R"(
  if (bad(inode)) return -5;
  if (n && !inode) return 0;
  err = write_inode_now(inode);
  if (err) return err;
  if (no_flush()) goto out;
  err = fuse_simple_request(1);
  if (err == -38) err = 0;
out:
  return err;)"),
              IsOkAndHolds(UnorderedElementsAre(
                  "if `bad(inode)` | returns -5", "if `!inode` | returns 0",
                  "if `err` | returns what write_inode_now returns",
                  "if `no_flush()` | returns 0")));
  EXPECT_THAT(RowsIn("while (n--) { if (bad(n)) continue;"
                     " if (fuse_simple_request(1)) return -5; } return n;"),
              IsOkAndHolds(ElementsAre("unless `n--` | returns `n`")));
  EXPECT_THAT(
      RowsIn("switch (n) { case 1: return -1; case 2: break;"
             " default: return -22; }"
             " return fuse_simple_request(1);"),
      IsOkAndHolds(UnorderedElementsAre("if `n` is `1` | returns -1",
                                        "if `n` is no case | returns -22")));
  EXPECT_THAT(RowsIn("asm goto(\"\" : : : : out);"
                     " return fuse_simple_request(1); out: return -5;"),
              IsOkAndHolds(ElementsAre(HasSubstr("an asm goto | returns -5"))));
  EXPECT_THAT(RowsIn("bad(1); return fuse_simple_request(1);"),
              IsOkAndHolds(ElementsAre()));
  // No path goes a side that what is known denies, nor one that Clang denies.
  EXPECT_THAT(
      RowsIn("err = 0; if (err) return -5; if (sizeof(n) < 2) return -1;"
             " return fuse_simple_request(1);"),
      IsOkAndHolds(ElementsAre()));
}

// A caller may give up too, and so may what sends any request.
TEST(BeforeSendTest, ACallerAndASenderHaveRowsOfTheirOwn) {
  EXPECT_THAT(
      RowsOf("static int f(int n) { return fuse_simple_request(n); }"
             "void by(int n) { if (n) f(n); }"
             "void leaves(int n) { if (!n) return; f(n); f(n); }"
             "int other(int n) { return n ? -5 : 0; }",
             {"f#1 derived | via=fuse_simple_request | op=25[FUSE_FLUSH]",
              "by reply#1 if `n` | via=none", "by enosys | via=none",
              "f#2 derived | via=fuse_copy_one | op=2[FORGET] | header=len",
              "f#3 derived | via=queue | opcode=0[never stored] | unsent=f"}),
      IsOkAndHolds(UnorderedElementsAre(
          "by before FUSE_FLUSH | unless `n` | returns nothing",
          "leaves before FUSE_FLUSH | if `!n` | returns nothing",
          "fuse_simple_request before any | if `!req` | returns -4",
          "queue before any | if `!connected()` | returns 0")));
}

// What sends for one that makes a request may lead to that one again, which has
// its rows by its opcode.
TEST(BeforeSendTest, AMakerIsNoSender) {
  EXPECT_THAT(
      RowsOf("int f(int n);"
             "static int mine(int n) {"
             " if (n == 3) fuse_simple_request(0);"
             " if (n > 5) return f(n - 5); return fuse_simple_request(n); }"
             "int f(int n) { if (!n) return -5; return mine(n); }",
             {"f#1 derived | via=mine | op=25[FUSE_FLUSH]"}),
      IsOkAndHolds(UnorderedElementsAre(
          "f before FUSE_FLUSH | if `!n` | returns -5",
          "mine before FUSE_FLUSH | unless `n > 5` | returns what "
          "fuse_simple_request returns",
          "mine before any | if `n > 5` | returns what f returns",
          "fuse_simple_request before any | if `!req` | returns -4",
          "queue before any | if `!connected()` | returns 0")));
}

// dir.c's fuse_rename2: one function makes both requests, by what it is given.
// The path that asks for the one gives up the other.
TEST(BeforeSendTest, TheCallThatGivesTheOpcodeIsTheOneThatSendsIt) {
  constexpr std::string_view kRename =
      "static int common(int opcode) { return fuse_simple_request(opcode); }"
      "static int checked(int flags) { return flags; }"
      "int rename2(int flags) { checked(flags);"
      " if (flags) return common(45); else return common(12); }"
      "int above(int flags) { if (bad(flags)) return -5;"
      " return rename2(flags); }";
  auto request = [](std::string_view call, std::string_view op) {
    return absl::StrCat(
        "common#1 derived | via=fuse_simple_request | "
        "caller=fs/fuse/file.c:rename2#",
        call, " | op=", op);
  };
  EXPECT_THAT(
      RowsOf(kRename, {request("1", "45[FUSE_RENAME2]"),
                       request("2", "12[FUSE_RENAME]")}),
      IsOkAndHolds(AllOf(
          Contains("rename2 before FUSE_RENAME2 | unless `flags` | returns "
                   "what common returns"),
          Contains("rename2 before FUSE_RENAME | if `flags` | returns what "
                   "common returns"),
          Contains("above before FUSE_RENAME,FUSE_RENAME2 | if `bad(flags)` | "
                   "returns -5"))));
  EXPECT_THAT(RowsOf(kRename, {request("3", "12[FUSE_RENAME]")}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("where does fs/fuse/file.c:common send by "
                                 "fuse_simple_request?")));
}

// Another architecture may have another.
TEST(BeforeSendTest, TheNamesOfAConditionHaveTheirValues) {
  EXPECT_THAT(
      RowsOf("int f(int n) { if (n > PAGE_SIZE) return -5;"
             " return fuse_simple_request(1); }",
             {"f#1 derived | via=fuse_simple_request | op=25[FUSE_FLUSH]"}),
      IsOkAndHolds(Contains("k value PAGE_SIZE | 4096")));
}

// What cannot be said stops the run.
TEST(BeforeSendTest, ASendThatNobodyFindsIsRefused) {
  constexpr std::string_view kTwo =
      "int f(int n) { if (n) return fuse_simple_request(1);"
      " return fuse_simple_request(2); }";
  EXPECT_THAT(
      RowsOf(kTwo,
             {"f#1 derived | via=fuse_simple_request | op=25[FUSE_FLUSH]",
              "f#2 derived | via=fuse_simple_request | op=12[FUSE_RENAME]"}),
      StatusIs(absl::StatusCode::kFailedPrecondition,
               HasSubstr("which call of fuse_simple_request in")));
  // Of one opcode it is no matter which; that has no name is a number.
  EXPECT_THAT(RowsOf("int f(int n) { if (n) return -5; fuse_simple_request(1);"
                     " return fuse_simple_request(2); }",
                     {"f#1 derived | via=fuse_simple_request | op=99[NEW]",
                      "f#2 derived | via=fuse_simple_request | op=99[NEW]"}),
              IsOkAndHolds(Contains("f before 99[NEW] | if `n` | returns -5")));
  EXPECT_THAT(RowsOf(kTwo, {"f#1 derived | via=fuse_simple_request | op=NEW"}),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("op= is not a number")));
  EXPECT_THAT(RowsOf(kTwo, {"f#1 derived | via=fuse_simple_request | "
                            "caller=fs/fuse/file.c:f | op=25[FUSE_FLUSH]"}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("which call of fs/fuse/file.c:f is it in")));
  EXPECT_THAT(RowsOf(kTwo, {"f#1 derived | via=queue | op=25[FUSE_FLUSH]"}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("where does fs/fuse/file.c:f send by queue")));
}

}  // namespace
}  // namespace dcfs

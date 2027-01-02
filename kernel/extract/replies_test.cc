// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Every condition on what the daemon wrote and what follows from it
// (replies.h), on the kernel's own patterns (dir.c, file.c, readdir.c, dev.c),
// and near misses.
#include "kernel/extract/replies.h"

#include <linux/fuse.h>

#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "absl/strings/substitute.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/read_functions.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/VirtualFileSystem.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::AnyOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::EndsWith;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::IsSupersetOf;
using ::testing::Not;

constexpr std::string_view kKernel = R"(
# 1 "include/uapi/linux/fuse.h"
struct fuse_attr { unsigned long size; unsigned mode; };
struct fuse_attr_out { struct fuse_attr attr; };
struct fuse_entry_out { unsigned long nodeid; struct fuse_attr attr; };
struct fuse_write_out { unsigned size; };
struct fuse_write_in { unsigned size; };
struct fuse_out_header { unsigned len; int error; };
struct fuse_dirent { unsigned namelen; char name[]; };
# 1 "include/linux/kernel.h"
typedef unsigned long size_t;
struct inode;
struct iov_iter;
struct time { int at; };
void *ERR_PTR(long error);
void *memchr(const void *s, int c, size_t n);
size_t strnlen(const char *s, size_t n);
size_t iov_iter_count(const struct iov_iter *i);
struct inode *ilookup5(unsigned long id, void *data);
int is_old(struct inode *inode);
int raw();
# 1 "fs/fuse/dir.c"
void fuse_make_bad(struct inode *inode) { is_old(inode); }
)";

// What each architecture has its own of: of x86-64 and of MIPS (v7.4).
struct Architecture {
  std::string_view errors;
  std::string_view page_shift;
  std::string_view warns_again;
};
constexpr Architecture kX86 = {
    .errors =
        "#define EOPNOTSUPP\t95 /* not supported */\n"
        "#define ENOSYS 38\n#define EWOULDBLOCK EAGAIN\n",
    .page_shift = "12",
    .warns_again = ""};
constexpr Architecture kMips = {
    .errors = "#define ENOSYS 89\n#define EOPNOTSUPP 122\n",
    .page_shift = "14",
    .warns_again = "if (ret) raw()"};

// The files of a kernel for it.
llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> FilesOf(
    const Architecture &architecture) {
  auto files = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
  auto add = [&](std::string_view path, const std::string &text) {
    files->addFile(path, /*ModificationTime=*/0,
                   llvm::MemoryBuffer::getMemBufferCopy(text));
  };
  add("/include/uapi/asm-generic/errno-base.h",
      "#define EPERM 1 /* Operation not permitted */\n#define ENOENT 2\n"
      "#define EIO 5\n#define ENOMEM 12\n#define EFAULT 14\n"
      "#define EINVAL 22\n");
  add("/arch/any/include/uapi/asm/errno.h",
      absl::StrCat("#include </include/uapi/asm-generic/errno-base.h>\n",
                   architecture.errors));
  add("/include/generated/autoconf.h",
      absl::StrCat("#define CONFIG_PAGE_SHIFT ", architecture.page_shift,
                   "\n#define AGAIN(ret) ", architecture.warns_again, "\n"));
  add("/include/vdso/page.h",
      "#define PAGE_SIZE ((1UL) << CONFIG_PAGE_SHIFT)\n"
      "#define PAGE_MASK (~(PAGE_SIZE - 1))\n"
      "#define ROUND(n, d) (((n) + (d) - 1) / (d))\n"
      "#define DIV_ROUND_UP ROUND\n"
      "#define WARN_ON(x) ({ int ret = !!(x); if ((ret) != 0) raw(); "
      "AGAIN(ret); ret; "
      "})\n");
  add("/include/asm-generic/bitops.h",
      "int arch_test_bit(int nr, const unsigned long *addr);\n");
  add("/include/linux/bitops.h",
      "#define bitop(op, nr, addr) ((nr) > 4 ? raw() : op(nr, addr))\n"
      "#define test_bit(nr, addr) bitop(arch_test_bit, nr, addr)\n"
      "#define same_page(a) ((a) / PAGE_SIZE == 0)\n");
  return files;
}
constexpr std::string_view kIncludes = R"(
#include </arch/any/include/uapi/asm/errno.h>
#include </include/generated/autoconf.h>
#include </include/vdso/page.h>
#include </include/asm-generic/bitops.h>
#include </include/linux/bitops.h>
)";

// What ReplyRows makes of `code`.
absl::StatusOr<Replies> RepliesOf(std::string_view code,
                                  const ReadFunctions &read,
                                  const std::vector<std::string> &requests,
                                  const Architecture &architecture = kX86) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(absl::StrCat(kIncludes, kKernel, code), {"-std=gnu11"},
                "fs/fuse/dir.c", FilesOf(architecture));
  EXPECT_THAT(unit, IsOk());
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  std::vector<Opcode> opcodes = {
      {.name = "FUSE_GETATTR", .value = FUSE_GETATTR}};
  return ReplyRows("k", contexts, "", read, requests, opcodes);
}

// The rows of `code`, whole.
absl::StatusOr<std::vector<std::string>> WholeRowsOf(
    std::string_view code, const ReadFunctions &read,
    const std::vector<std::string> &requests,
    const Architecture &architecture = kX86) {
  ASSIGN_OR_RETURN(Replies replies,
                   RepliesOf(code, read, requests, architecture));
  return std::move(replies.rows);
}

// The rows of what refuses, and of what is not followed.
absl::StatusOr<std::vector<std::string>> AllRefusalsOf(std::string_view code) {
  ASSIGN_OR_RETURN(Replies replies, RepliesOf(code, {}, {}));
  return std::move(replies.refusals);
}

// The same without the values of an architecture, and whose answer each is
// about.
absl::StatusOr<std::vector<std::string>> RowsOf(
    std::string_view code, const ReadFunctions &read = {}) {
  absl::StatusOr<std::vector<std::string>> rows = WholeRowsOf(code, read, {});
  if (rows.ok()) {
    std::erase_if(*rows, [](std::string_view row) {
      return absl::StartsWith(row, "k value ");
    });
    for (std::string &row : *rows) {
      std::vector<std::string> parts = absl::StrSplit(row, " | for=");
      row = parts.front();
    }
  }
  return rows;
}

// Whether a function with `body`, that has `o`, a reply, has a row.
absl::StatusOr<std::vector<std::string>> RowsIn(std::string_view others,
                                                std::string_view body) {
  return RowsOf(absl::StrCat(others, "int f(struct fuse_entry_out *o) { ", body,
                             " return 0; }"));
}

std::string Row(std::string_view rest) {
  return absl::StrCat("k fs/fuse/dir.c:", rest);
}

// dir.c's fuse_invalid_attr and fuse_do_getattr (v7.3). A macro is said by what
// it stands for too.
TEST(RepliesTest, APredicateAndWhoAsksItAreRows) {
  EXPECT_THAT(
      RowsOf(R"(
int fuse_valid_type(int m) { return (m & __SCHAR_MAX__) == 8; }
static _Bool fuse_valid_size(unsigned long size) { return size <= 9; }
int fuse_invalid_attr(struct fuse_attr *attr) {
  return !fuse_valid_type(attr->mode) || !fuse_valid_size(attr->size);
}
int fuse_do_getattr(struct inode *inode) {
  struct fuse_attr_out outarg;
  int err = raw();
  if (!err) {
    if (fuse_invalid_attr(&outarg.attr) || is_old(inode)) {
      fuse_make_bad(inode);
      err = -5;
    }
  }
  return err;
})"),
      IsOkAndHolds(ElementsAre(
          Row("fuse_do_getattr reply#1 if `fuse_invalid_attr(&outarg.attr) || "
              "is_old(inode)` | then returns -EIO, and `inode` is bad | else "
              "goes on"),
          Row("fuse_invalid_attr reply#1 holds if "
              "`!fuse_valid_type(attr->mode) || !fuse_valid_size(attr->size)`"),
          Row("fuse_valid_size reply#1 holds if `size <= 9`"),
          Row("fuse_valid_type reply#1 holds if `(m & __SCHAR_MAX__) == 8`, "
              "which is `(m & 127) == 8`"))));
}

// A condition that is all of one macro is said by what that stands for, also
// where it says when another is asked.
// No proof: what Clang makes of a macro has no model to prove against. None
// tried.
TEST(RepliesTest, AConditionAroundAnotherIsSaidByWhatItsMacroStandsFor) {
  EXPECT_THAT(RowsIn("#define IS_DIR(m) (((m) & 7) == 4)\n",
                     "if (IS_DIR(o->attr.mode)) {"
                     " if (o->nodeid > 9) return -5; }"),
              IsOkAndHolds(Contains(HasSubstr(
                  "if `o->nodeid > 9` where `IS_DIR(o->attr.mode)`, which is "
                  "`(((o->attr.mode) & 7) == 4)` | then"))));
}

// What an architecture has its own of is written by its name, whatever it is
// there: the numbers of the errors, the size of a page, and how a bit is
// tested. A row of its own tells each number. A macro of FUSE's own is said by
// what it stands for.
// No proof: what Clang makes of a macro has no model to prove against. None
// tried.
TEST(RepliesTest, TheRowsAreAlikeOnEachArchitecture) {
  constexpr std::string_view kCode = R"(
# 1 "include/uapi/linux/fuse.h"
#define FUSE_NOT_HERE ENOSYS
#define FUSE_MANY (4 * 2)
# 1 "fs/fuse/dir.c"
int refuses(struct fuse_entry_out *o, int err) {
  if (o->nodeid == PAGE_SIZE) return -EOPNOTSUPP;
  if (o->nodeid & ~PAGE_MASK) return -EIO;
  if (o->nodeid && err == -FUSE_NOT_HERE) return -ENOSYS;
  if (test_bit(3, &o->nodeid)) return -EINVAL;
  if (o->nodeid > FUSE_MANY) return -EPERM;
  if (DIV_ROUND_UP(o->nodeid, PAGE_SIZE) > 9) return -EIO;
  WARN_ON(o->nodeid == 7);
  if (o->nodeid && same_page(9)) return -EIO;
  return 0;
})";
  auto rows_on = [&](const Architecture &architecture,
                     const std::vector<std::string> &values) {
    std::vector<testing::Matcher<std::string>> rows = {
        HasSubstr("asks `WARN_ON(o->nodeid == 7)`"),
        HasSubstr("asks `o->nodeid && same_page(9)`"),
        HasSubstr("reply#1 if `o->nodeid == PAGE_SIZE` | then returns "
                  "-EOPNOTSUPP | "),
        HasSubstr("reply#2 if `o->nodeid & ~PAGE_MASK` | then returns -EIO | "),
        HasSubstr("reply#3 if `o->nodeid && err == -FUSE_NOT_HERE`, which is "
                  "`o->nodeid && err == -ENOSYS` | then returns -ENOSYS | "),
        HasSubstr("reply#4 if `test_bit(3, &o->nodeid)` | then returns "
                  "-EINVAL "),
        HasSubstr("reply#5 if `o->nodeid > FUSE_MANY`, which is `o->nodeid > "
                  "(4 * 2)` | then returns -1 | "),
        HasSubstr("reply#6 if `DIV_ROUND_UP(o->nodeid, PAGE_SIZE) > 9`, which "
                  "is `(((o->nodeid) + (PAGE_SIZE) - 1) / (PAGE_SIZE)) > 9` "),
    };
    for (const std::string &value : values) {
      rows.emplace_back(testing::StrEq(absl::StrCat("k value ", value)));
    }
    EXPECT_THAT(WholeRowsOf(kCode, {}, {}, architecture),
                IsOkAndHolds(testing::ElementsAreArray(rows)));
  };
  rows_on(kX86, {"EINVAL | 22", "EIO | 5", "ENOSYS | 38", "EOPNOTSUPP | 95",
                 "PAGE_MASK | 18446744073709547520", "PAGE_SIZE | 4096"});
  rows_on(kMips, {"EINVAL | 22", "EIO | 5", "ENOSYS | 89", "EOPNOTSUPP | 122",
                  "PAGE_MASK | 18446744073709535232", "PAGE_SIZE | 16384"});
}

// dev.c's fuse_block_alloc since v7.2.3, and ext_map.c's fuse_ext_map_is_dax
// (v7.4): what returned before is no part of what the last `return` says, so
// the row says when that one is run.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, APredicateAfterAnotherReturnSaysWhere) {
  for (auto [before, where] :
       std::vector<std::pair<std::string_view, std::string_view>>{
           {"", ""},
           {"raw();", ""},
           {"if (!ready) return 1;", " where not `!ready`"},
           {"if (ready)", " where `ready`"},
           {"if (!ready) return 1; if (o->attr.size && raw()) return 1;",
            " where not `!ready`, more that it asked"},
           {"if (o->attr.size) return 1;", " where not `o->attr.size`"},
           {"if (ready || raw()) return 1;", " where not `raw()`, not `ready`"},
           {"if (ready && raw()) return 1;", " where more that it asked"},
           {"switch (ready) { case 1: return 1; case 2: return 0; }",
            " where more that it asked"},
       }) {
    EXPECT_THAT(
        RowsOf(absl::StrCat("_Bool f(struct fuse_entry_out *o, int ready) { ",
                            before, " return o->nodeid > 3; return 0; }")),
        IsOkAndHolds(Contains(testing::EndsWith(
            absl::StrCat(" holds if `o->nodeid > 3`", where)))))
        << before;
  }
}

// What says how much there is, and not whether, is no predicate.
TEST(RepliesTest, AFunctionThatSaysWhetherIsAPredicate) {
  EXPECT_THAT(
      RowsOf("int none(struct fuse_entry_out *o) { return !o->nodeid; }"
             "long minus(struct fuse_entry_out *o) { return -o->nodeid; }"),
      IsOkAndHolds(ElementsAre(Row("none reply#1 holds if `!o->nodeid`"))));
}

TEST(RepliesTest, ARuleSaysWhoseAnswerItIsAbout) {
  EXPECT_THAT(
      WholeRowsOf(
          "int f(struct fuse_entry_out *o) {"
          " if (o->nodeid) return 7; return 0; }",
          {}, {"k fs/fuse/dir.c:f#1 derived | via=g | op=3[GETATTR] | in="}),
      IsOkAndHolds(ElementsAre(
          Row("f reply#1 if `o->nodeid` | then returns 7 | else returns 0"
              " | for=FUSE_GETATTR"))));
}

// The ends of the two sides of `if (outarg.nodeid == 7)`, after `before` and
// with `after` behind it; the condition is a row only when they differ.
std::string EndsOf(std::string_view before, std::string_view then,
                   std::string_view after) {
  absl::StatusOr<std::vector<std::string>> rows = RowsOf(absl::StrCat(
      "int f(struct inode *inode) { struct fuse_entry_out outarg; ", before,
      " if (outarg.nodeid == 7) ", then, after, " }"));
  EXPECT_THAT(
      rows,
      IsOkAndHolds(
          Contains(HasSubstr("reply#1 if `outarg.nodeid == 7` ")).Times(1)));
  std::string row = rows->front();
  std::vector<std::string> fields =
      absl::StrSplit(row, absl::MaxSplits(" | ", 1));
  return fields.back();
}

// The end of a path is a constant that the function returns on all of them.
TEST(RepliesTest, AnEndIsWhatEveryPathReturns) {
  // dev.c's fuse_dev_do_write: the error is set before it is known.
  EXPECT_EQ(EndsOf("int err = -22;", "goto out;",
                   " err = raw(); out: return err ? err : raw();"),
            "then returns -EINVAL | else goes on");
  // file.c's fuse_send_write: and is returned by `?:`.
  EXPECT_EQ(EndsOf("int err = raw();", "err = -5;", " return err ?: raw();"),
            "then returns -EIO | else goes on");
  EXPECT_EQ(EndsOf("int err = 0;", "return -5;", " return err ?: 3;"),
            "then returns -EIO | else returns 3");
  EXPECT_EQ(EndsOf("int err = 0;", "return -5;", " return err ? 4 : 3;"),
            "then returns -EIO | else returns 3");
  EXPECT_EQ(EndsOf("int err = 1;", "return -5;", " return err ? 4 : 3;"),
            "then returns -EIO | else returns 4");
  EXPECT_EQ(EndsOf("", "return raw() ? 4 : 3;", " return -5000;"),
            "then returns 3 or 4 | else returns -5000");
  // A condition that is known has one side.
  EXPECT_EQ(EndsOf("int err = 0;", "err = -5;",
                   " if (!err) return 1; if (__builtin_expect(!!err, 0))"
                   " return -err; return 2;"),
            "then returns 5 | else returns 1");
  // One that is no variable's, or is made by a sign that is not followed.
  EXPECT_EQ(
      EndsOf("int err = 1;", "return ~err;", " outarg.nodeid = 1; return 0;"),
      "then goes on | else returns 0");
  // More than one end, none, and a loop.
  EXPECT_EQ(EndsOf("", "{ for (;;) raw(); }", " return 0;"),
            "then goes on | else returns 0");
  EXPECT_EQ(EndsOf("int n = 0;", "{ if (raw()) return -5; return 0; }",
                   " while (raw()) n = 1; return n;"),
            "then returns -EIO or 0 | else returns 0 or 1");
  EXPECT_EQ(EndsOf("_Bool bad = 4;", "return bad;", " return 0;"),
            "then returns 1 | else returns 0");
}

// From 7.3.10 fs/fuse returns fuse_EIO("..."), `#define fuse_EIO(fmt, ...)
// (pr_notice_once(...), -EIO)`: the value of a comma is its right side, also
// when it is nested, and when it is stored. The left is still run: a
// fuse_make_bad there still makes the inode bad. ext_map.c's
// fuse_ext_map_iomap_begin (v7.4): a said refusal, then a condition that is
// not said makes the inode bad and returns fuse_EIO, then a later fuse_EIO.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, ARefusalAfterTheInodeIsBadIsARow) {
  constexpr std::string_view kMacro = R"(
#define pr_notice_once(fmt, ...) raw()
#define fuse_EIO(fmt, ...) (pr_notice_once(fmt, ##__VA_ARGS__), -EIO)
)";
  struct Case {
    std::string_view others;
    std::string_view code;
    std::string_view row;
  };
  Case cases[] = {
      {.others = kMacro,
       .code = "int f(struct fuse_entry_out *o) {"
               " if (o->nodeid) return fuse_EIO(\"bad\"); return 0; }",
       .row = "f reply#1 if `o->nodeid` | then returns -EIO | else returns 0"},
      {.others = "",
       .code = "int f(struct fuse_entry_out *o) {"
               " if (o->nodeid) return (raw(), (raw(), -5)); return 0; }",
       .row = "f reply#1 if `o->nodeid` | then returns -EIO | else returns 0"},
      {.others = "",
       .code = "int f(struct inode *inode, struct fuse_entry_out *o) {"
               " if (o->nodeid) return (fuse_make_bad(inode), -5); return 0; }",
       .row = "f reply#1 if `o->nodeid` | then returns -EIO, and `inode` is "
              "bad | else returns 0"},
      {.others = kMacro,
       .code = "int f(struct fuse_entry_out *o) { int err = 0;"
               " if (o->nodeid) err = fuse_EIO(\"bad\"); return err; }",
       .row = "f reply#1 if `o->nodeid` | then returns -EIO | else returns 0"},
  };
  for (const Case &one : cases) {
    EXPECT_THAT(RowsOf(absl::StrCat(one.others, one.code)),
                IsOkAndHolds(ElementsAre(Row(one.row))))
        << one.code;
  }
  EXPECT_THAT(
      RowsOf(R"(
#define pr_notice_once(fmt, ...) raw()
#define fuse_EIO(fmt, ...) (pr_notice_once(fmt, ##__VA_ARGS__), -EIO)
int f(struct inode *inode, struct fuse_entry_out *o) {
  if (!o->nodeid) return fuse_EIO("missing");
  if (raw()) { fuse_make_bad(inode); return fuse_EIO("dax"); }
  if (raw()) return fuse_EIO("overflow");
  return 0;
})"),
      IsOkAndHolds(ElementsAre(
          Row("f reply#1 if `!o->nodeid` | then returns -EIO | else returns "
              "-EIO or 0, and `inode` may be bad"),
          Row("f reply#2 if `raw()` | then returns -EIO, and `inode` is bad "
              "| else returns -EIO or 0"),
          Row("f reply#3 if `raw()` | then returns -EIO | else returns 0"))));
}

// inode.c's fuse_fill_super: parse_param keeps a flag under a said
// condition, and fill_super refuses when the flag is missing. The rest
// may return anything. No proof: what the analysis makes of C has no
// model to prove against. None tried.
TEST(RepliesTest, AMissingMountOptionIsARow) {
  EXPECT_THAT(
      RowsOf(R"(
#define invalfc(fsc, fmt, ...) (raw(), -EINVAL)
struct conn { unsigned long mode; int present; };
extern struct conn *conn;
int parse(struct fuse_entry_out *o, void *fsc) {
  if (!o->attr.mode) return invalfc(fsc, "bad");
  conn->mode = o->nodeid;
  conn->present = 1;
  return 0;
}
int send_init(void) { return raw(); }
int fill(void) {
  if (!conn->present) return -EINVAL;
  return send_init();
})"),
      IsOkAndHolds(ElementsAre(
          Row("fill reply#1 if `!conn->present` | then returns -EINVAL | else "
              "goes on"),
          Row("parse reply#1 if `!o->attr.mode` | then returns -EINVAL | else "
              "returns 0"))));
}

// dev_uring.c's fuse_uring_conn_init keeps a flag alone once a said check has
// passed, and fuse_uring_cmd refuses when the flag is missing. No proof: what
// the analysis makes of C has no model to prove against. None tried.
TEST(RepliesTest, AMissingFlagKeptAloneIsARow) {
  EXPECT_THAT(
      RowsOf(R"(
struct conn { int io_uring; };
extern struct conn *conn;
int init(struct fuse_entry_out *o) {
  if (!o->attr.mode) return -EINVAL;
  conn->io_uring = 1;
  return 0;
}
int cmd(void) {
  if (!conn->io_uring) return -EIO;
  return 0;
})"),
      IsOkAndHolds(ElementsAre(
          Row("cmd reply#1 if `!conn->io_uring` | then returns -EIO | else "
              "returns 0"),
          Row("init reply#1 if `!o->attr.mode` | then returns -EINVAL | else "
              "returns 0"))));
}

// Where both sides may do anything, what tells them apart is an error that one
// alone returns: file.c's fuse_perform_write.
TEST(RepliesTest, AnErrorOfOneSideIsSaid) {
  EXPECT_EQ(EndsOf("long res = raw(); int err; do { err = raw(); ", "err = -5;",
                   " } while (!err && raw()); if (!res) return err;"
                   " return res;"),
            "then returns -EIO or goes on | else goes on");
  // One that both return, and a constant that is no error.
  for (std::string_view then : {"raw();", "{ if (raw()) return 3; }"}) {
    EXPECT_THAT(
        RowsOf(absl::StrCat("int f(struct fuse_entry_out *o) {"
                            " if (o->nodeid) ",
                            then, " if (raw()) return -5; return raw(); }")),
        IsOkAndHolds(ElementsAre(Row("f asks `o->nodeid`"))))
        << then;
  }
}

// What may change a variable in a way that is not followed makes it unknown.
TEST(RepliesTest, AValueThatMayChangeIsNotKnown) {
  for (std::string_view change : {"err++;", "err += 1;", "take(&err);",
                                  R"(asm("" : "=r"(err));)", "err = raw();"}) {
    EXPECT_EQ(EndsOf("extern void take(int *); int err = -5;", "return 1;",
                     absl::StrCat(change, " return err;")),
              "then returns 1 | else goes on")
        << change;
  }
  EXPECT_EQ(EndsOf("static int err = -5;", "return 1;", " return err;"),
            "then returns 1 | else goes on");
}

// The inode is bad only where every path made it so; it may be where one did.
TEST(RepliesTest, AnInodeIsBadOnEveryPath) {
  EXPECT_EQ(EndsOf("", "{ fuse_make_bad(inode); return raw(); }", " return 0;"),
            "then goes on, and `inode` is bad | else returns 0");
  for (std::string_view then :
       {"{ if (raw()) fuse_make_bad(inode); return -5; }",
        "{ if (raw()) raw(); else fuse_make_bad(inode); return -5; }"}) {
    EXPECT_EQ(EndsOf("", then, " return 0;"),
              "then returns -EIO, and `inode` may be bad | else returns 0")
        << then;
  }
}

// A function that fs/fuse calls refuses for its caller, on the side of a
// condition that says so, and where it is only called: inode.c's
// fuse_change_attributes_i and fuse_size_change_allowed (v7.4). No proof: what
// the analysis makes of C has no model to prove against. None tried.
TEST(RepliesTest, WhatACalledFunctionRefusesIsAnEnd) {
  constexpr std::string_view kOthers =
      "struct conn { int conn_error; }; extern struct conn *conn;"
      "extern void end(struct inode *inode, long pos);"
      "_Bool allowed(struct inode *inode) {"
      " if (!raw()) return 1; fuse_make_bad(inode); return 0; }"
      "int either(struct inode *inode) {"
      " if (raw()) return raw(); fuse_make_bad(inode); return 0; }"
      "int first(struct inode *inode) {"
      " if (raw()) { fuse_make_bad(inode); return 0; } return raw(); }"
      "int both(struct inode *inode) {"
      " if (raw()) { fuse_make_bad(inode); return 0; }"
      " fuse_make_bad(inode); return raw(); }"
      "void fuse_chan_abort(struct conn *c, _Bool why) { raw(); }"
      "void fuse_abort_conn(struct conn *c) { raw(); }"
      "void breaks(void) { conn->conn_error = 1; }"
      "void fails(struct inode *inode) { end(inode, -5); }"
      "void bad(struct inode *inode);"
      "void again(struct inode *inode, int n) {"
      " if (n) again(inode, n - 1); bad(inode); }"
      "void bad(struct inode *inode) { allowed(inode); fuse_make_bad(inode); }"
      "void f(struct inode *inode, struct fuse_entry_out *o) {";
  auto rows = [&](std::string_view body) {
    return RowsOf(absl::StrCat(kOthers, body, " raw(); }"));
  };
  constexpr std::string_view kIsBad =
      " | then goes on, and `inode` is bad | else goes on";
  struct Case {
    std::string_view asks;
    std::string_view then;
    std::string_view ends = {};
  };
  Case cases[] = {
      {.asks = "o->nodeid && !allowed(inode)", .then = "return;"},
      {.asks = "o->nodeid && __builtin_expect(!!(!allowed(inode)), 0)",
       .then = "return;"},
      {.asks = "o->nodeid", .then = "bad(inode);"},
      {.asks = "o->nodeid",
       .then = "again(inode, 3);",
       .ends = " | then goes on, and `inode` is bad, and an inode of "
               "allowed's may be bad, and an inode of bad's may be bad | else "
               "goes on"},
      {.asks = "o->nodeid", .then = "both(inode);"},
      {.asks = "o->nodeid",
       .then = "{ if (allowed(inode)) fuse_make_bad(inode); }"},
      {.asks = "o->nodeid",
       .then = "fuse_chan_abort(conn, 0);",
       .ends = " | then goes on, and the connection is aborted | else goes on"},
      {.asks = "o->nodeid",
       .then = "fuse_abort_conn(conn);",
       .ends = " | then goes on, and the connection is aborted | else goes on"},
      {.asks = "o->nodeid",
       .then = "breaks();",
       .ends = " | then goes on, and the connection has an error | else goes "
               "on"},
  };
  for (const Case &one : cases) {
    EXPECT_THAT(rows(absl::StrCat("if (", one.asks, ") ", one.then)),
                IsOkAndHolds(ElementsAre(
                    Row(absl::StrCat("f reply#1 if `", one.asks, "`",
                                     one.ends.empty() ? kIsBad : one.ends)))))
        << one.asks << one.then;
  }
  // It may have refused.
  constexpr std::string_view kThenMay =
      " | then goes on, and `inode` may be bad | else goes on";
  constexpr std::string_view kElseMay =
      " | then goes on | else goes on, and `inode` may be bad";
  for (Case one :
       {Case{.asks = "o->nodeid", .then = "allowed(inode);", .ends = kThenMay},
        Case{.asks = "o->nodeid && allowed(inode)",
             .then = "return;",
             .ends = kElseMay},
        Case{.asks = "o->nodeid && either(inode)",
             .then = "return;",
             .ends = kElseMay},
        Case{.asks = "o->nodeid && !either(inode)",
             .then = "return;",
             .ends = kThenMay},
        Case{.asks = "o->nodeid", .then = "first(inode);", .ends = kThenMay},
        Case{.asks = "o->nodeid",
             .then = "while (raw()) first(inode);",
             .ends = kThenMay}}) {
    EXPECT_THAT(rows(absl::StrCat("if (", one.asks, ") ", one.then)),
                IsOkAndHolds(ElementsAre(Row(
                    absl::StrCat("f reply#1 if `", one.asks, "`", one.ends)))))
        << one.asks << one.then;
  }
  // What it gives another is its own.
  EXPECT_THAT(rows("if (o->nodeid) fails(inode);"),
              IsOkAndHolds(ElementsAre(Row("f asks `o->nodeid`"))));
}

// Which error a condition asks for says what the function did that gave it,
// also where the error was kept. No proof: what the analysis makes of C has no
// model to prove against. None tried.
TEST(RepliesTest, AConditionOnAnErrorSaysWhatWasDone) {
  // The rows of a condition that has `asks`, after `before`.
  auto rows = [](std::string_view before, std::string_view asks) {
    return RowsOf(absl::StrCat(
        "int refuses(struct inode *inode) {"
        " if (raw()) { fuse_make_bad(inode); return -5; } return 0; }"
        "void f(struct inode *inode, struct fuse_entry_out *o) { int n;",
        before, " if (", asks, " && o->nodeid) return; raw(); }"));
  };
  auto is_bad = [](std::string_view asks) {
    return IsOkAndHolds(ElementsAre(
        Row(absl::StrCat("f reply#1 if `", asks,
                         " && o->nodeid` | then goes on, and `inode` is "
                         "bad | else goes on, and `inode` may be bad"))));
  };
  for (std::string_view asks :
       {"refuses(inode)", "refuses(inode) < 0", "refuses(inode) <= -5",
        "refuses(inode) == -5", "refuses(inode) != 0", "!(refuses(inode) >= 0)",
        "!(refuses(inode) > -5)", "(n = refuses(inode)) < 0"}) {
    EXPECT_THAT(rows("", asks), is_bad(asks));
  }
  // It may have refused on both sides, whatever these ask.
  auto none = [](std::string_view asks) {
    return IsOkAndHolds(ElementsAre(
        Row(absl::StrCat("f asks `", asks,
                         " && o->nodeid` | both goes on, and `inode` may be "
                         "bad"))));
  };
  for (std::string_view asks : {"-refuses(inode) > 0", "refuses(inode) < raw()",
                                "(unsigned)refuses(inode) > 5",
                                "refuses(inode) != 0xffffffffffffffffUL"}) {
    EXPECT_THAT(rows("", asks), none(asks));
  }
  for (std::string_view before :
       {"n = refuses(inode);", "int m = refuses(inode); n = m;"}) {
    EXPECT_THAT(rows(before, "n"), is_bad("n")) << before;
  }
  for (std::string_view before :
       {"n = refuses(inode); n += raw();", "n = refuses(inode); n = raw();",
        "n = raw(); if (raw()) n = refuses(inode);"}) {
    EXPECT_THAT(rows(before, "n"), none("n")) << before;
  }
}

// Which inode is bad is said; and of functions that call one another, what one
// may do. No proof: what the analysis makes of C has no model to prove against.
// None tried.
TEST(RepliesTest, WhichInodeIsBadIsSaid) {
  constexpr std::string_view kOthers =
      "struct conn { int conn_error; }; extern struct conn *conn;"
      "extern struct inode *other; struct inode **held(void);"
      "extern void take(struct inode **inode);"
      "void bad(struct inode *inode) { fuse_make_bad(inode); }"
      "void moved(struct inode *inode) { inode = other; fuse_make_bad(inode); }"
      "void taken(struct inode *inode) { take(&inode); fuse_make_bad(inode); }"
      "void pong(struct inode *inode);"
      "void ping(struct inode *inode) { if (raw()) pong(inode); }"
      "void pong(struct inode *inode) {"
      " ping(inode); fuse_make_bad(inode); conn->conn_error = 1; }"
      "void fuse_chan_abort(void);"
      "void called(int n) { if (n) fuse_make_bad(other); }"
      "void aborts(int n) { fuse_chan_abort(); }"
      "\n#define wait_event_killable(c) "
      "({ int r = 0; if (!(c)) r = raw(); r; })\n"
      "void sends(void) { int err; raw(); err = wait_event_killable(raw());"
      " if (!err) return; if (raw()) fuse_chan_abort(); }"
      "struct ends { void (*one)(int); int (*many)(void); void (*wait)(void);"
      " long (*calm)(void); int (*(*more)(void))(void); };"
      "struct ends ends[] = {{ called, 0, sends }, { aborts }};"
      "int a(void) { fuse_chan_abort(); return 1; }"
      "int b(void) { return 2; } int c(void) { return 3; }"
      "int d(void) { return 4; } int e(void) { return 5; }"
      "int (*all[])(void) = { a, b, c, d, e };"
      "long p(void) { return 1; } long q(void) { return 2; }"
      "long r(void) { return 3; } long s(void) { return 4; }"
      "long t(void) { return 5; } long (*calm[])(void) = { p, q, r, s, t };"
      "extern struct ends *some;"
      "void leads(char n) { some->many(); } void (*led)(char) = leads;"
      "void passes(short n) { some->one(n); } void (*pass)(short) = passes;"
      "void uncalled(int n, int m) { fuse_chan_abort(); }"
      "extern void (*none)(int, int);"
      "void f(struct inode *inode, struct fuse_entry_out *o) {";
  struct Case {
    std::string_view then;
    std::string_view ends;
  };
  constexpr Case kCases[] = {
      {.then = "fuse_make_bad(other);", .ends = "`other` is bad"},
      {.then = "bad(other);", .ends = "`other` is bad"},
      {.then = "bad(*held());", .ends = "`*held()` is bad"},
      {.then = "moved(inode);", .ends = "an inode of moved's is bad"},
      {.then = "taken(inode);", .ends = "an inode of taken's is bad"},
      {.then = "ping(inode);",
       .ends = "an inode of pong's may be bad, and the connection may have an "
               "error"},
      {.then = "ends->one(1);",
       .ends = "an inode of called's may be bad, and the connection may be "
               "aborted"},
      {.then = "pass(1);",
       .ends = "an inode of called's may be bad, and the connection may be "
               "aborted"},
      {.then = "ends->many(); fuse_make_bad(other);",
       .ends = "`other` is bad, and what ends.many calls may refuse too"}};
  for (const Case &one : kCases) {
    EXPECT_THAT(
        RowsOf(absl::StrCat(kOthers, "if (o->nodeid) { ", one.then, " } }")),
        IsOkAndHolds(ElementsAre(
            Row(absl::StrCat("f reply#1 if `o->nodeid` | then goes on, and ",
                             one.ends, " | else goes on")))))
        << one.then;
  }
  // One of too many: what it does is not said, which the row says where it has
  // an END; but that tells no side from the other.
  for (auto [then, pointer] :
       {std::pair<std::string_view, std::string_view>{"ends->many();",
                                                      "ends.many"},
        {"all[raw()]();", "a pointer to int (void)"},
        {"led(1);", "ends.many"},
        {"switch (raw()) { case 1: ends->many(); }", "ends.many"}}) {
    EXPECT_THAT(
        RowsOf(absl::StrCat(kOthers, "if (o->nodeid) ", then,
                            " fuse_make_bad(other); }")),
        IsOkAndHolds(ElementsAre(Row(absl::StrCat(
            "f asks `o->nodeid` | both goes on, and `other` is bad, and what ",
            pointer, " calls may refuse too")))))
        << then;
  }
  EXPECT_THAT(
      RowsOf(absl::StrCat(kOthers,
                          "switch (o->nodeid) { case 1: ends->many(); break;"
                          " case 2: raw(); } fuse_make_bad(other); }")),
      IsOkAndHolds(ElementsAre(
          Row("f asks `o->nodeid` | both goes on, and `other` is bad, and "
              "what ends.many calls may refuse too"))));
  EXPECT_THAT(
      RowsOf(absl::StrCat(kOthers,
                          "switch (o->nodeid) { case 1: ends->many(); break;"
                          " case 2: fuse_make_bad(other); } }")),
      IsOkAndHolds(ElementsAre(Row(
          "f reply#1 if `o->nodeid` | `2`: goes on, and `other` is bad, and "
          "what ends.many calls may refuse too | `1`, else: goes on, and "
          "what ends.many calls may refuse too"))));
  // That is no END by itself. One of many that refuse nothing, or of none; and
  // who is killed as it waits for an answer.
  for (std::string_view then : {"ends->calm();", "none(1, 2);", "sends();",
                                "ends->wait();", "ends->many();"}) {
    EXPECT_THAT(RowsOf(absl::StrCat(kOthers, "if (o->nodeid) ", then, " }")),
                IsOkAndHolds(ElementsAre(Row("f asks `o->nodeid`"))))
        << then;
  }
}

// An abort refuses nothing only where the program was killed before it, as in
// dev.c's request_wait_answer (v7.4).
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, OnlyAnAbortAfterAKillIsNoRefusal) {
  constexpr std::string_view kOthers =
      "\n#define wait_event_killable(c) "
      "({ int r = 0; if (!(c)) r = raw(); r; })\n"
      "#define wait_event(c) ({ int r = 0; if (!(c)) r = raw(); r; })\n"
      "void fuse_chan_abort(void);";
  constexpr std::string_view kKilled =
      "err = wait_event_killable(raw()); if (!err) return; ";
  auto rows = [&](std::string_view body) {
    return RowsOf(absl::StrCat(
        kOthers, "void request_wait_answer(int n) { int err, no;", body,
        "} void f(struct fuse_entry_out *o) {"
        " if (o->nodeid) request_wait_answer(1); }"));
  };
  for (std::string_view body :
       {"if (n) fuse_chan_abort();",
        "err = wait_event(raw()); if (!err) return; fuse_chan_abort();",
        "err = wait_event_killable(raw()); fuse_chan_abort();",
        "err = wait_event_killable(raw()); if (err) return; fuse_chan_abort();",
        "err = wait_event_killable(raw()); if (!no) return; fuse_chan_abort();",
        "err = wait_event_killable(raw()); if (!err) return; else raw();"
        " fuse_chan_abort();",
        "err = wait_event_killable(raw()); if (!err) raw(); fuse_chan_abort();",
        "err = wait_event_killable(raw()); if (!err) { raw(); return; }"
        " fuse_chan_abort();",
        "err = wait_event_killable(raw()); raw(); if (!err) return;"
        " fuse_chan_abort();",
        "if (n) goto out; err = wait_event_killable(raw());"
        " if (!err) return; raw(); out: fuse_chan_abort();",
        "switch (n) { case 1: err = wait_event_killable(raw());"
        " if (!err) return; raw(); case 2: fuse_chan_abort(); }",
        "if (n) { err = wait_event_killable(raw()); if (!err) return; }"
        " fuse_chan_abort();"}) {
    EXPECT_THAT(rows(body), IsOkAndHolds(ElementsAre(HasSubstr("aborted"))))
        << body;
  }
  for (std::string_view then :
       {"fuse_chan_abort();", "if (n) { raw(); fuse_chan_abort(); }",
        "fuse_chan_abort(); out: raw();"}) {
    EXPECT_THAT(rows(absl::StrCat(kKilled, then)),
                IsOkAndHolds(ElementsAre(Row("f asks `o->nodeid`"))))
        << then;
  }
  EXPECT_THAT(rows("err = wait_event_killable(raw()); if (!err) { return; }"
                   " fuse_chan_abort();"),
              IsOkAndHolds(ElementsAre(Row("f asks `o->nodeid`"))));
}

// One that returns nothing refuses by the error that it gives another, as
// file.c's fuse_aio_complete_req does; and by the connection's: inode.c's
// process_init_reply.
TEST(RepliesTest, AnErrorThatIsGivenOrKeptIsAnEnd) {
  constexpr std::string_view kEnd =
      "struct conn { int conn_error; }; extern struct conn *conn;"
      "extern void end(struct inode *inode, long pos);"
      "extern void (*later)(int);"
      "void f(struct inode *inode, struct fuse_entry_out *o) { long pos = 1;";
  auto ends = [&](std::string_view then) {
    return RowsOf(absl::StrCat(kEnd, "if (o->nodeid) { ", then, " } }"));
  };
  EXPECT_THAT(ends("pos = -5; end(inode, pos);"),
              IsOkAndHolds(ElementsAre(
                  Row("f reply#1 if `o->nodeid` | then goes on, and end is "
                      "given -EIO | else goes on"))));
  EXPECT_THAT(ends("if (raw()) { pos = -5; end(inode, pos); }"),
              IsOkAndHolds(Contains(
                  Row("f reply#1 if `o->nodeid` | then goes on, and end may be "
                      "given -EIO | else goes on"))));
  EXPECT_THAT(ends("conn->conn_error = 1;"),
              IsOkAndHolds(ElementsAre(
                  Row("f reply#1 if `o->nodeid` | then goes on, and the "
                      "connection has an error | else goes on"))));
  // What is stored may be one.
  EXPECT_THAT(ends("conn->conn_error = raw();"),
              IsOkAndHolds(ElementsAre(
                  Row("f reply#1 if `o->nodeid` | then goes on, and the "
                      "connection may have an error | else goes on"))));
  for (std::string_view then :
       {"end(inode, pos);", "pos = -1; end(inode, pos);",
        "pos = raw() ? -5 : -12; end(inode, pos);", "later(-5);",
        "conn->conn_error = 0;"}) {
    EXPECT_THAT(ends(then), IsOkAndHolds(ElementsAre(Row("f asks "
                                                         "`o->nodeid`"))))
        << then;
  }
}

// What no path comes to, or nothing runs, refuses nothing.
TEST(RepliesTest, AConditionThatIsNotRunIsOnlyListed) {
  for (std::string_view body :
       {"int n = 0; if (n) { if (o->nodeid) return -5; }",
        "int n = 0; if (n) { switch (o->nodeid) { case 1: return -5; } }",
        "raw(sizeof(({ if (o->nodeid) return -5; 1; })));"}) {
    EXPECT_THAT(RowsIn("", body),
                IsOkAndHolds(ElementsAre(Row("f asks `o->nodeid`"))))
        << body;
  }
}

// A function with no value to return only says whether `inode` is bad.
TEST(RepliesTest, AFunctionWithNoValueGoesOn) {
  EXPECT_THAT(
      RowsOf("void f(struct inode *inode, struct fuse_entry_out *o) {"
             " if (o->nodeid) { fuse_make_bad(inode); return; } raw(); }"),
      IsOkAndHolds(ElementsAre(
          Row("f reply#1 if `o->nodeid` | then goes on, and `inode` is bad | "
              "else goes on"))));
}

// What the daemon wrote is followed through what is given it.
TEST(RepliesTest, WhatIsMadeOfAReplyIsFollowed) {
  constexpr std::string_view kOthers =
      "static int twice(int n) { return 2 * n; }"
      "static int first(const char *s) { return s[0]; }"
      "struct holder { struct fuse_write_out out; struct inode *inode; };"
      "extern struct holder *held; enum { ONE = 1 };"
      "static struct inode *found(struct fuse_entry_out *o) {"
      " return ilookup5(o->nodeid, 0); }"
      "static int is_one(void) { return raw() == 1; }"
      "static long minus(struct fuse_entry_out *o) { return -o->nodeid; }";
  for (std::string_view body :
       {"unsigned long n = o->nodeid; if (n) return -5;",
        "unsigned long n; n = o->nodeid + 1; if (n) return -5;",
        "if (twice(o->nodeid) == 2) return -5;",
        "if (held->out.size > 4) return -5;",
        "if (strnlen((const char *)o, 4) == 4) return -5;",
        "if (memchr((const char *)o, 0, 4)) return -5;",
        "const char *at = memchr(o, 0, 4); if (at) return -5;",
        "const char *at = memchr((const void *)o, 0, 4); if (at) return -5;",
        "if (memchr(((struct fuse_dirent *)o)->name, 0, 4)) return 1;",
        "if (o->nodeid == ONE) return -5;",
        "held->out.size = o->nodeid; if (minus(o)) return -5;",
        "const char *at = memchr((const char *)o, 0, 4); if (at) return -5;",
        "if (({ unsigned long n = o->nodeid; n; })) return -5;",
        "if (is_old(ilookup5(o->nodeid, 0)) && o->nodeid) return -5;"}) {
    EXPECT_THAT(RowsIn(kOthers, body),
                IsOkAndHolds(Contains(HasSubstr(":f reply#1 if "))))
        << body;
  }
  // The kernel's own: an inode that was found by a node id, a size, and what a
  // parameter that no reply is given has.
  for (std::string_view body :
       {"struct inode *i = ilookup5(o->nodeid, 0); if (is_old(i)) return 1;",
        "if (is_old(found(o))) return 1;", "if (is_one()) return 1;",
        "if (sizeof(o->nodeid) == 8) return -5;", "if (raw()) return -5;",
        "if (first(\"\")) return -5;", "if (held->inode) return -5;"}) {
    EXPECT_THAT(RowsIn(kOthers, body), IsOkAndHolds(IsEmpty())) << body;
  }
}

// dev.c: how long what the daemon writes is, there alone; and its error, but
// not where it is handed on.
TEST(RepliesTest, TheLengthAndTheErrorOfAnAnswer) {
  constexpr std::string_view kWrite =
      "int f(struct iov_iter *from) { struct fuse_out_header oh;"
      " if (iov_iter_count(from) < sizeof(oh)) return -22;"
      " if (oh.error > 0) return -22; int err = oh.error;"
      " if (err) return -5; unsigned len = oh.len; if (len > 9) return -7;"
      " return 0; }";
  EXPECT_THAT(RowsOf(kWrite),
              IsOkAndHolds(ElementsAre(HasSubstr("if `oh.error > 0`"),
                                       HasSubstr("if `len > 9`"))));
  EXPECT_THAT(RowsOf(absl::StrCat("\n# 1 \"fs/fuse/dev.c\"\n", kWrite)),
              IsOkAndHolds(ElementsAre(
                  HasSubstr("reply#1 if `iov_iter_count(from) < sizeof(oh)`"),
                  HasSubstr("reply#2 if `oh.error > 0`"),
                  HasSubstr("reply#3 if `len > 9`"))));
}

// A condition whose sides come to the same, or that is no `if`, has a line too,
// of another kind.
TEST(RepliesTest, AConditionThatRefusesNothingIsListed) {
  constexpr std::string_view kBody =
      "int n = 0; if (0 && o->nodeid) return -5; if (o->nodeid == 1) n = raw();"
      " while (o->nodeid == 2) n = raw(); do n = raw(); while (o->nodeid == 3);"
      " for (; o->nodeid == 4;) n = raw(); for (;;) { if (raw()) break; }"
      " switch (o->nodeid) { default: n = raw(); }"
      " n = o->nodeid == 5 ? raw() : 1; n = o->nodeid ?: 1;"
      " n = o->nodeid ?: 2; return n;";
  EXPECT_THAT(
      RowsIn("", kBody),
      IsOkAndHolds(ElementsAre(
          Row("f asks `0 && o->nodeid`"), Row("f asks `o->nodeid == 1`"),
          Row("f asks `o->nodeid == 2`"), Row("f asks `o->nodeid == 3`"),
          Row("f asks `o->nodeid == 4`"), Row("f asks `o->nodeid == 5`"),
          Row("f asks `o->nodeid`, 3 times"))));
}

// A number of the daemon's is no error, though it is asked for as one is.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, ANumberOfTheDaemonsIsNoError) {
  for (std::string_view made :
       {"int n = o->attr.mode;", "int n; n = o->attr.mode & 7;"}) {
    EXPECT_THAT(RowsIn("", absl::StrCat(made, " if (!n) return -5;")),
                IsOkAndHolds(ElementsAre(Row(
                    "f reply#1 if `!n` | then returns -EIO | else returns 0"))))
        << made;
  }
  EXPECT_THAT(RowsIn("extern int import_ubuf(int mode);",
                     "int n = import_ubuf(o->attr.mode); if (n) return -5;"),
              IsOkAndHolds(ElementsAre(Row("f asks `n`"))));
  // Nor is one that an error may be in.
  EXPECT_THAT(
      RowsIn("", "int n = o->attr.mode; if (raw()) n = -2; if (n) return n;"),
      IsOkAndHolds(ElementsAre(Row("f asks `n`"))));
}

// Which error it is that a condition under one on the answer decides, and what
// is done but for want of memory.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, EachRefusalIsSaid) {
  EXPECT_THAT(
      RowsIn("", "if (o->nodeid & 1) { if (raw()) return -2; return -5; }"),
      IsOkAndHolds(Contains(
          Row("f reply#2 if `raw()` where `o->nodeid & 1` | then returns "
              "-ENOENT | else returns -EIO"))));
  constexpr std::string_view kFind =
      "extern void *find(unsigned long id); extern struct inode *inode;";
  EXPECT_THAT(
      RowsIn(kFind,
             "if (o->nodeid & 1) { void *p = find(o->nodeid);"
             " if (!p) { fuse_make_bad(inode); return -5; }"
             " return -12; }"),
      IsOkAndHolds(Contains(HasSubstr(
          "if `!p` where `o->nodeid & 1` | then returns -EIO, and `inode` is "
          "bad | else returns -ENOMEM"))));
  EXPECT_THAT(RowsIn(kFind,
                     "if (o->nodeid & 1) { void *p = find(o->nodeid);"
                     " if (!p) return -12; return -5; }"),
              IsOkAndHolds(Contains(
                  HasSubstr("if `!p` where `o->nodeid & 1` | then returns "
                            "-ENOMEM | else returns -EIO"))));
  // An error that is asked for around one is not said; a number that is less
  // than another is no error.
  EXPECT_THAT(RowsIn("",
                     "int e = raw() + o->nodeid; if (e) {"
                     " if (o->nodeid & 1) return -5; }"),
              IsOkAndHolds(Contains(
                  HasSubstr("if `o->nodeid & 1` | then returns -EIO | else"))));
  EXPECT_THAT(RowsIn("", "int e = raw(); if (e < o->attr.mode) return -5;"),
              IsOkAndHolds(Contains(HasSubstr(
                  "if `e < o->attr.mode` | then returns -EIO | else"))));
}

// A condition that is kept, or given to another, is asked too.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, AConditionThatIsKeptIsListed) {
  EXPECT_THAT(
      RowsIn("extern void set(int ok);",
             "int ok = o->nodeid <= 9 && raw(); set(!o->attr.mode); set(ok);"
             " _Bool is; is = o->nodeid; WARN_ON(o->nodeid == 7);"),
      IsOkAndHolds(ElementsAre(Row("f asks `!o->attr.mode`"),
                               Row("f asks `WARN_ON(o->nodeid == 7)`"),
                               Row("f asks `o->nodeid <= 9 && raw()`"))));
}

// So is one that is but a call. No proof: what the analysis makes of C has no
// model to prove against. None tried.
TEST(RepliesTest, ACallThatIsKeptIsListed) {
  constexpr std::string_view kOthers =
      "\n# 1 \"include/linux/fs.h\"\n"
      "extern _Bool valid(int mode); extern int import_ubuf(int mode);"
      "extern unsigned full_name_hash(int mode); int odd(int mode);"
      "int half(int mode) { return mode / 2; }"
      "int odd(int mode) { return mode % 2 == 1; }"
      "\n# 1 \"fs/fuse/dir.c\"\n"
      "int is_dir(int mode) { return mode == 4; }"
      "int mixed(int mode) { if (mode) return mode; return !mode; }"
      "void nothing(int mode) { if (mode) return; }"
      "extern void set(int ok);";
  EXPECT_THAT(
      RowsIn(kOthers,
             "int ok = valid(o->attr.mode); set(is_dir(o->attr.mode));"
             " set(full_name_hash(o->attr.mode)); ok = mixed(o->attr.mode);"
             " valid(o->attr.mode + 1); nothing(o->attr.mode);"
             " set(import_ubuf(o->attr.mode)); set(odd(o->attr.mode));"
             " set(half(o->attr.mode));"
             " raw(), nothing(o->attr.mode + 3);"
             " if (raw()) valid(o->attr.mode + 2);"),
      IsOkAndHolds(
          ElementsAre(Row("f asks `is_dir(o->attr.mode)`"),
                      Row("f asks `odd(o->attr.mode)`"),
                      Row("f asks `valid(o->attr.mode)`"),
                      HasSubstr("is_dir reply#1"), HasSubstr("mixed asks"),
                      HasSubstr("mixed reply#1"), HasSubstr("nothing asks"))));
  // One that nobody knows may say that something holds.
  EXPECT_THAT(RowsIn("extern int is_such(int mode); extern int is_so(int mode);"
                     "extern void set(int ok);",
                     "set(is_such(o->attr.mode)); set(is_so(o->nodeid));"
                     " set(is_so(1));"),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("is_so, is_such")));
  // So may one of any other type but a _Bool, whose rows are as of a condition.
  for (std::string_view type :
       {"unsigned", "long", "unsigned long", "unsigned char", "enum is"}) {
    EXPECT_THAT(
        RowsIn(absl::StrCat("enum is { NO, YES }; extern ", type,
                            " is_such(int mode); extern void set(int ok);"),
               "set(is_such(o->attr.mode));"),
        StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("is_such")))
        << type;
  }
  EXPECT_THAT(RowsIn("extern _Bool is_such(int mode); extern void set(int ok);",
                     "set(is_such(o->attr.mode));"),
              IsOkAndHolds(ElementsAre(Row("f asks `is_such(o->attr.mode)`"))));
}

// A condition whose sides refuse alike is listed with what both come to.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, WhatBothSidesComeToIsSaid) {
  constexpr std::string_view kOthers =
      "struct conn { int conn_error; }; extern struct conn *conn;";
  EXPECT_THAT(
      RowsIn(kOthers, "if (o->nodeid) { raw(); return -5; } else return -5;"),
      IsOkAndHolds(ElementsAre(Row("f asks `o->nodeid` | both returns -EIO"))));
  EXPECT_THAT(RowsIn(kOthers,
                     "if (o->nodeid) raw(); conn->conn_error = 1;"
                     " return raw();"),
              IsOkAndHolds(ElementsAre(
                  Row("f asks `o->nodeid` | both goes on, and the connection "
                      "has an error"))));
  EXPECT_THAT(
      RowsIn(kOthers,
             "if (o->nodeid) raw(); if (raw()) return raw();"
             " if (o->nodeid) raw(); return -5;"),
      IsOkAndHolds(ElementsAre(Row("f asks `o->nodeid`"),
                               Row("f asks `o->nodeid` | both returns -EIO"))));
  EXPECT_THAT(
      RowsIn(kOthers,
             "switch (o->nodeid) { case 1: raw(); default: return -5; "
             "}"),
      IsOkAndHolds(ElementsAre(Row("f asks `o->nodeid` | both returns -EIO"))));
}

// What BUILD_BUG_ON asks in min() and clamp(), as readdir.c's bufsize and
// notify.c's num have them, is asked of the compiler: no side of it is run, and
// nothing after it is under it. A call that only warns may be run.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, WhatTheBuildFailsAtIsNoSide) {
  constexpr std::string_view kMacros = R"(
#define ASSERT(c, how) do { __attribute__((noreturn)) extern void bad(void) \
  __attribute__((how("no"))); if (!(c)) bad(); } while (0)
#define CHECKED(how, x, y) ({ __auto_type a = (x); __auto_type b = (y); \
  ASSERT(!(__builtin_constant_p(a > b) && a > b), how); a < b ? a : b; })
)";
  constexpr std::string_view kAsks =
      "unsigned n = CHECKED($0, o->attr.mode, 9); if (raw()) return -5;"
      " raw(n);";
  EXPECT_THAT(RowsIn(kMacros, absl::Substitute(kAsks, "error")),
              IsOkAndHolds(Not(Contains(AnyOf(
                  HasSubstr("where not"), HasSubstr("reply#1 if `CHECKED"))))));
  EXPECT_THAT(RowsIn(kMacros, absl::Substitute(kAsks, "warning")),
              IsOkAndHolds(Contains(HasSubstr("reply#1 if `CHECKED"))));
}

// The names that min() makes are numbered over a unit: not in a row.
TEST(RepliesTest, ANumberedNameIsNotInARow) {
  EXPECT_THAT(
      RowsIn("",
             "unsigned long __UNIQUE_ID_x = o->nodeid;"
             " if (__UNIQUE_ID_x > __SCHAR_MAX__) return -5;"),
      IsOkAndHolds(ElementsAre(Row("f reply#1 if `__UNIQUE_ID_x > "
                                   "__SCHAR_MAX__` | then returns -EIO | else "
                                   "returns 0"))));
}

// What a person read has a row of its own.
TEST(RepliesTest, ARuleThatWasReadIsARow) {
  ReadFunctions read = {{"open-id",
                         {.does = ReadFunction::Does::kRule,
                          .words = "the id is known; else EIO",
                          .sources = {"fs/fuse/a.c:f", "fs/fuse/b.c:g?"}}}};
  EXPECT_THAT(RowsOf("", read),
              IsOkAndHolds(ElementsAre("k rule open-id | fs/fuse/a.c:f "
                                       "fs/fuse/b.c:g? | the id is known; else "
                                       "EIO")));
}

// What fs/fuse keeps of an answer in a struct of its own for the next request.
constexpr std::string_view kKept =
    "struct conn { int no_open; int also; unsigned long id;"
    " struct inode *root; };"
    "extern struct conn *conn;"
    "long PTR_ERR(const void *ptr);"
    "static struct inode *made(struct fuse_entry_out *o) {"
    " if (o->nodeid) return ERR_PTR(o->nodeid); return conn->root; }"
    "static struct inode *again(struct fuse_entry_out *o) {"
    " return made(o); }"
    "static struct inode *full(struct fuse_entry_out *o) {"
    " return ERR_PTR(-12); }"
    "static int is_such(struct fuse_entry_out *o) {"
    " if (o->nodeid > 7) return 1; return 0; }"
    "struct param { int : 3; int what; struct inode *of; };"
    "union both { long more; int what; };"
    "void set_it(int *at);"
    "static void take(struct param *p) { if (p->what) conn->no_open = 1; }"
    "static void tell(struct fuse_entry_out *o, int *at) {"
    " if (o->nodeid > 7) *at = 1; }"
    "static void pass(struct fuse_entry_out *o, int *at) { tell(o, at); }"
    "static void count(struct fuse_entry_out *o, int *at) {"
    " if (o->nodeid > 7) ++*at; }"
    "static void clear(int *at) { *at = 0; }"
    "static void note(void) { conn->no_open = 1; }"
    "static void note_in(void) { conn->no_open = 1; }"
    "static void note_deep(void) { note_in(); }"
    "static void note_any(void) { conn->no_open = 1; }"
    "void any(void) { note_any(); }"
    "static void note_later(void) { conn->no_open = 1; }"
    "void (*const later[])(void) = { note_later };"
    "void ask_later(void (*end)(void)); void later_too(void)"
    " { ask_later(note_later); }";

// file.c's `fc->no_open = 1` after an ENOSYS, and fuse_conn's fields that INIT
// sets.
TEST(RepliesTest, WhatIsKeptOfAnAnswerIsFollowed) {
  constexpr std::string_view kOwn =
      "static void own(struct fuse_entry_out *o, int n) {"
      " tell(o, &n); if (n) conn->no_open = 1; }"
      "int next(void) { if (conn->no_open) return -5; return 0; }";
  constexpr std::string_view kNext =
      "int next(void) { if (conn->no_open) return -5; return 0; }";
  for (std::string_view keeps :
       {"if (o->nodeid == 3) conn->no_open = 1;", "conn->no_open = o->nodeid;",
        "conn->no_open |= o->nodeid == 3;",
        "if (o->nodeid == 3) conn->no_open++;",
        "if (o->nodeid == 3) { int *at = &conn->no_open; *at = 1; }",
        R"(if (o->nodeid == 3) asm("" : "=m"(conn->no_open));)",
        "if (o->nodeid == 3) *&conn->no_open = 1;",
        "if (o->nodeid == 3) set_it(&conn->no_open);",
        "if (o->nodeid == 3) note();", "if (o->nodeid == 3) note_deep();",
        "if (raw() && o->nodeid == 3) { if (raw()) conn->no_open = 1; }",
        "if (o->nodeid) conn->also = 1; if (conn->also) conn->no_open = 1;",
        // inode.c's process_init_reply, until and since FUSE_ALLOW_IDMAP.
        "_Bool ok = 1; if (o->nodeid > 7) ok = 0; if (!ok) conn->no_open = 1;",
        "int ok; if (o->nodeid > 7) ok = 0; else ok = 1; if (!ok) note();",
        "int n = 0; if (o->nodeid > 7) n++; if (n) conn->no_open = 1;",
        "int n = 0; if (o->nodeid > 7) n |= 4; if (n) conn->no_open = 1;",
        "if (is_such(o)) conn->no_open = 1;",
        // v7.2's `struct fuse_chan_param cp = {.max_write = ...}`.
        "struct param p = {.what = o->nodeid}; take(&p);",
        "int n = 0; tell(o, &n); if (n) conn->no_open = 1;",
        "struct conn *c = conn; if (o->nodeid == 3) c->no_open |= 2;",
        "int n = 0, *p = &n; *p = o->nodeid; if (n) conn->no_open = 1;",
        "int *at; at = &conn->no_open; *at = o->nodeid; if (*at) note();",
        // Each way to a place that a pointer leads to.
        "if (o->nodeid == 3) { int *at = &conn->no_open; at[0] = 1; }",
        "if (o->nodeid == 3) { int *at = &conn->no_open; *(at + 0) = 1; }",
        "if (o->nodeid == 3) { int *at = &conn->no_open; *(0 + at) = 1; }",
        "if (o->nodeid == 3) { int *at = &conn->no_open; *at++ = 1; }",
        "tell(o, &conn->no_open);", "count(o, &conn->no_open);",
        "int n = 0; if (raw()) n = o->attr.mode; if (n) note();",
        "int n = 0; pass(o, &n); if (n) note();", "own(o, 0);",
        "union both b = {.what = o->nodeid}; if (b.what) note();",
        // Where that side only refuses: xattr.c's no_removexattr.
        "if (o->nodeid == 3) { conn->no_open = 1; return -95; }",
        "int e = o->nodeid; if (e) { conn->no_open = 1; e = -95; } return e;",
        // An error that a function gives as a pointer: v7.3's fuse_link.
        "if (PTR_ERR(made(o)) == -38) conn->no_open = 1;",
        "if (PTR_ERR(again(o)) == -38) conn->no_open = 1;"}) {
    EXPECT_THAT(
        RowsIn(absl::StrCat(kKept, keeps.starts_with("own(") ? kOwn : kNext),
               keeps),
        IsOkAndHolds(Contains(HasSubstr(
            ":next reply#1 if `conn->no_open` | then returns -EIO | else "
            "returns 0"))))
        << keeps;
  }
}

// The backing file of an inode (fuse_i.h's fuse_inode_backing_set), which an
// exchange puts there: by assembly on x86-64, by a function on arm64. A pointer
// that is stored, by assembly on arm64 and by an assignment on x86-64, says
// nothing by being there.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, AnExchangeIsKeptAndAStoreIsNotOnEachArchitecture) {
  constexpr std::string_view kMacros = R"(
#define xchg(ptr, v) ({ __typeof__(ptr) __ai_ptr = (ptr); CHANGE(v); })
#define xchg_none() struct inode **__ai_ptr
#define smp_store_release(p, v) do { __typeof__(p) __p = (p); STORE(v); } while (0)
extern struct node { struct inode *root; } *node;
long arch_xchg(unsigned long v, void *at);
int next(void) { if (node->root) return -5; return 0; }
)";
  constexpr std::string_view kByAssembly =
      "#define CHANGE(v) asm(\"xchg\" : \"+m\"(*__ai_ptr) : \"r\"(v))\n"
      "#define STORE(v) *__p = (v)\n";
  constexpr std::string_view kByFunction =
      "#define CHANGE(v) arch_xchg((unsigned long)(v), __ai_ptr)\n"
      "#define STORE(v) asm(\"stlr\" : \"=Q\"(*__p) : \"r\"(v))\n";
  for (std::string_view how : {kByAssembly, kByFunction}) {
    std::string others = absl::StrCat("\n", how, kMacros);
    EXPECT_THAT(RowsIn(others, "if (o->nodeid == 3) xchg(&node->root, 0);"),
                IsOkAndHolds(Contains(
                    HasSubstr(":next reply#1 if `node->root` | then "))))
        << how;
    EXPECT_THAT(
        RowsIn(others,
               "if (o->nodeid == 3) smp_store_release(&node->root, 0);"),
        IsOkAndHolds(Not(Contains(HasSubstr(":next ")))))
        << how;
    // What is like an exchange of the field, and is none.
    for (std::string_view none :
         {"xchg_none();", "struct inode **__ai_ptr = &node->root;",
          "struct inode **at = 0; xchg(at, 0);",
          "xchg(*(struct inode ***)node->root, 0);"}) {
      EXPECT_THAT(
          RowsIn(others, absl::StrCat("if (o->nodeid == 3) { ", none, " }")),
          IsOkAndHolds(Not(Contains(HasSubstr(":next ")))))
          << how << none;
    }
  }
}

// What is stored whatever the daemon says, by who is run at another time too,
// and a value that says nothing of whether it was stored.
TEST(RepliesTest, WhatIsKeptOfNoAnswerIsNotFollowed) {
  for (std::string_view keeps :
       {"conn->no_open = 1;", "if (raw()) conn->no_open = 1;",
        "conn->id = o->nodeid; conn->no_open = 1;",
        "if (raw()) { conn->id = o->nodeid; conn->no_open = 1; }",
        "if (o->nodeid == 3) conn->no_open = raw();",
        "if (o->nodeid == 3) note_any();", "if (o->nodeid == 3) note_later();",
        "if (o->nodeid == 3) { struct conn own; own.no_open = 1; }",
        "if (o->nodeid == 3) conn->root = 0;",
        "if (PTR_ERR(full(o)) == -38) conn->no_open = 1;", "conn->no_open++;",
        "clear(&conn->no_open);",
        "extern int **all; if (o->nodeid == 3) { int *at = *all; *at = 1; }",
        "struct param p = {.of = conn->root}; take(&p);",
        "struct fuse_write_out w = {.size = o->nodeid};",
        // What is no place of a name, and the daemon's own record.
        "tell(o, 0);", "tell(o, (int *)~0ul);", "tell(o, (int *)(2ul * 8));",
        "tell(o, (int *)(8ul + 8));", "tell(o, (int *)&o->attr.mode);",
        // A flag that says nothing of the daemon, and an error, which is its
        // caller's business.
        "int ok = 1; if (raw()) ok = 0; raw(o->nodeid); if (!ok) note();",
        "int e = 0; if (o->nodeid > 7) e = -5; if (e) conn->no_open = 1;",
        "extern int *at; if (o->nodeid == 3) *at = 1;",
        "raw(sizeof(({ if (o->nodeid == 3) conn->no_open = 1; 1; })));",
        "if (o->nodeid == 3) { int n = 0; int *at = &n; *at = 1; }"}) {
    EXPECT_THAT(RowsIn(absl::StrCat(kKept,
                                    "int next(void) { if (conn->no_open ||"
                                    " conn->root) return -5; return 0; }"),
                       keeps),
                IsOkAndHolds(Not(Contains(HasSubstr(":next ")))))
        << keeps;
  }
  // What a tracepoint keeps is for who looks on.
  EXPECT_THAT(
      RowsIn("\n# 1 \"fs/fuse/fuse_trace.h\"\n"
             "struct entry { unsigned long id; }; extern struct entry *entry;"
             "int next(void) { return entry->id ? -5 : 0; }\n"
             "# 1 \"fs/fuse/dir.c\"\n",
             "entry->id = o->nodeid;"),
      IsOkAndHolds(IsEmpty()));
}

// A struct that a function has one of, or that has such a one in it, is made
// for one request: file.c's fuse_io_args.
TEST(RepliesTest, WhatIsKeptForOneRequestIsNot) {
  EXPECT_THAT(
      RowsIn("struct part { int done; }; struct whole { struct part part;"
             " int more; }; extern struct whole *whole;"
             "int one(void) { struct part part = {0}; return part.done; }"
             "int next(void) { if (whole->more) return -5; return 0; }",
             "if (o->nodeid == 3) whole->more = 1;"),
      IsOkAndHolds(Not(Contains(HasSubstr(":next ")))));
}

// A store that is not followed has a row, by what it looks like, and a function
// that asks what was stored there says that it may ask more.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, AStoreThatIsNotFollowedIsSaid) {
  constexpr std::string_view kOthers =
      "\n# 1 \"include/linux/fs.h\"\n"
      "struct file { unsigned f_mode; }; extern struct file *file;"
      "void set_it(int *at);"
      "struct inode { struct conn *ops; }; extern struct inode *of;\n"
      "# 1 \"fs/fuse/dir.c\"\n"
      "struct part { int done; }; extern struct part *part;"
      "int one(void) { struct part p = {0}; return p.done; }"
      "struct conn { unsigned long bits; struct inode *root; };"
      "extern struct conn *conn;"
      "int next(void) { if ($0) return -5; return 0; }";
  for (auto [store, asks, row] : std::vector<std::array<std::string_view, 3>>{
           {"part->done = 1;", "part->done",
            "a field of one request | part.done"},
           {"file->f_mode |= 1;", "file->f_mode & 1",
            "a field that is not of fs/fuse | file.f_mode"},
           {"conn->root = 0;", "conn->root",
            "a field that is given no flag | conn.root"},
           {"of->ops = 0;", "of->ops",
            "a field that is given no flag | inode.ops"},
           {"set_it(&part->done);", "part->done",
            "a field whose address is handed out | part.done"}}) {
    EXPECT_THAT(
        AllRefusalsOf(absl::StrCat(absl::Substitute(kOthers, asks),
                                   "int f(struct fuse_entry_out *o) {"
                                   " if (o->nodeid == 3) ",
                                   store, " return 0; }")),
        IsOkAndHolds(IsSupersetOf(
            {absl::StrCat("k unfollowed ", row),
             std::string(
                 "k fs/fuse/dir.c:next refusals | by=- | else returns -EIO"
                 " | at least these")})))
        << store;
  }
  // One that says whether something holds.
  EXPECT_THAT(
      AllRefusalsOf(absl::StrCat(absl::Substitute(kOthers, "part->done"),
                                 "_Bool says(void) { return part->done == 1; }"
                                 "int f(struct fuse_entry_out *o) {"
                                 " if (o->nodeid == 3) part->done = 1;"
                                 " return 0; }")),
      IsOkAndHolds(Contains(AllOf(HasSubstr(":says refusals | "),
                                  EndsWith(" | at least these")))));
  // Of a local, its type.
  EXPECT_THAT(AllRefusalsOf("extern struct inode *held;"
                            "int f(struct fuse_entry_out *o) { int e = 0;"
                            " struct inode *i = 0;"
                            " if (o->nodeid == 3) { e = -5; i = held; }"
                            " if (i) return -22; return e; }"),
              IsOkAndHolds(ElementsAre(
                  "k fs/fuse/dir.c:f refusals | by=reply#1 | at least these",
                  "k unfollowed a local that may have an error | int",
                  "k unfollowed a local that points | struct inode *")));
  // What an error in a local leads to: `next` may ask more, and `f`, which only
  // asks whether there was one, may not.
  EXPECT_THAT(
      AllRefusalsOf(absl::StrCat(absl::Substitute(kOthers, "conn->bits"),
                                 "int f(struct fuse_entry_out *o) { int e = 0;"
                                 " if (o->nodeid > 7) e = -5;"
                                 " if (e) conn->bits = 1; return 0; }")),
      IsOkAndHolds(AllOf(
          Contains("k unfollowed a local that may have an error | int"),
          Contains("k fs/fuse/dir.c:next refusals | by=- | else returns -EIO"
                   " | at least these"),
          Not(Contains(
              AllOf(HasSubstr(":f refusals"), HasSubstr("at least these")))))));
  // Nothing of what the daemon says decides it, or it is followed.
  EXPECT_THAT(
      AllRefusalsOf(absl::StrCat(absl::Substitute(kOthers, "conn->bits"),
                                 "int f(struct fuse_entry_out *o) {"
                                 " if (o->nodeid == 3) conn->bits = 1;"
                                 " if (raw()) file->f_mode = 1; return 0; }")),
      IsOkAndHolds(Not(Contains(
          AnyOf(HasSubstr("unfollowed"), HasSubstr("at least these"))))));
}

// A condition on what was kept, or on what the kernel has of its own, says
// where the answer at hand makes it asked: ioctl.c's FUSE_IOCTL_RETRY.
TEST(RepliesTest, WhereAConditionIsAskedIsSaid) {
  EXPECT_THAT(
      RowsIn("",
             "if (o->nodeid & 1) { if (!raw()) return -5;"
             " if (raw() == 2) return 3; } else if (raw()) return -12;"),
      IsOkAndHolds(ElementsAre(
          Row("f reply#1 if `o->nodeid & 1` | then returns -EIO or 0 or 3 | "
              "else returns -ENOMEM or 0"),
          Row("f reply#2 if `!raw()` where `o->nodeid & 1` | then returns -EIO "
              "| else returns 0 or 3"),
          Row("f reply#3 if `raw()` where not `o->nodeid & 1` | then returns "
              "-ENOMEM | else returns 0"))));
  // The parts of the condition itself are not said.
  EXPECT_THAT(RowsIn("",
                     "if (o->nodeid & 1) {"
                     " if ((raw() == 1 || raw() == 2) && raw()) return -5; }"),
              IsOkAndHolds(Contains(HasSubstr(
                  ":f reply#2 if `(raw() == 1 || raw() == 2) && raw()` where "
                  "`o->nodeid & 1` | then returns -EIO"))));
  // Of `X && Y`, each part that holds; and not one that a loop asks again.
  EXPECT_THAT(
      RowsIn(kKept,
             "conn->id = o->nodeid; if (o->nodeid == 1 && o->attr.mode) {"
             " if (conn->id == 2) return -5; }"),
      IsOkAndHolds(Contains(
          Row("f reply#2 if `conn->id == 2` where `o->attr.mode`, `o->nodeid "
              "== 1` | then returns -EIO | else returns 0"))));
}

// A condition on the answer at hand says so too, of it and of what is kept:
// dev.c's `nbytes != sizeof(oh)`, and file.c's mapping of a file that was
// opened with FOPEN_DIRECT_IO.
TEST(RepliesTest, WhereAConditionOnTheAnswerIsAskedIsSaid) {
  EXPECT_THAT(
      RowsIn(kKept,
             "conn->id = o->nodeid;"
             " if (conn->id == 2) { if (o->attr.mode) return -5; }"),
      IsOkAndHolds(Contains(HasSubstr(
          "if `o->attr.mode` where `conn->id == 2` | then returns -EIO"))));
  EXPECT_THAT(RowsIn("extern struct fuse_out_header *h;",
                     "if (h->error) return o->nodeid & 1 ? -5 : 0;"),
              IsOkAndHolds(Contains(HasSubstr(
                  "if `o->nodeid & 1` where `h->error` | then returns -EIO"))));
  // Not of what a path to it goes round: nobody asked it there.
  EXPECT_THAT(RowsIn("",
                     "if (!raw()) { if (o->attr.mode) return 7; }"
                     " if (o->nodeid & 1) return -5;"),
              IsOkAndHolds(Contains(
                  HasSubstr("if `o->nodeid & 1` | then returns -EIO"))));
}

// What is kept makes no rule of a condition that is on no answer.
TEST(RepliesTest, WhatIsAskedOfTheKernelsOwnForWhatIsKeptHasNoRow) {
  EXPECT_THAT(RowsIn(kKept,
                     "conn->id = o->nodeid; if (conn->id == 2) {"
                     " if (raw()) return -5; }"),
              IsOkAndHolds(Not(Contains(HasSubstr("raw()")))));
}

// What refuses on both sides, or on neither, and one that only asks whether
// there was an error, are none: near each line of fs/fuse is run where some
// answer was a success.
TEST(RepliesTest, WhatIsAskedElsewhereHasNoRow) {
  for (std::string_view body :
       {"if (o->nodeid & 1) { if (raw()) return 2; }",
        "int e = raw(); if (o->nodeid & 1) { if (e) return -5; }",
        "int e = raw(); if (o->nodeid & 1) { if (e < 0) return -5; }",
        "int e = raw(); if (o->nodeid & 1) { if (!e) return -5; }",
        "int e = same_page(raw()+o->nodeid); if (!e) if (raw()==3) return -5;",
        "while (o->nodeid & 1) raw(); if (raw()) return -5;",
        "switch (o->nodeid) { case 1: if (raw()) return -5; }"}) {
    EXPECT_THAT(RowsIn("", body),
                IsOkAndHolds(Not(Contains(HasSubstr(" where ")))))
        << body;
  }
}

// What a number that the daemon wrote is looked up for: whether there is one.
TEST(RepliesTest, WhatIsFoundByANumberIsAskedFor) {
  constexpr std::string_view kOthers =
      "struct file { int mode; }; struct file *fget(unsigned long fd);"
      "struct req { struct req *next; unsigned long id; };"
      "extern struct req *reqs;"
      "struct conn { struct inode *root; }; extern struct conn *conn;"
      "void *make(size_t n) __attribute__((alloc_size(1)));"
      "struct req *made(unsigned long n) __attribute__((malloc));"
      "static struct req *of(unsigned long id) {"
      " for (struct req *each = reqs; each; each = each->next) {"
      "  if (each->id == id) return each; } return 0; }"
      "static struct req *again(unsigned long id) { return of(id); }";
  for (std::string_view asks :
       {"struct inode *i = ilookup5(o->nodeid, 0); if (!i) return -5;",
        "struct inode *i; i = ilookup5(o->nodeid, 0); if (!i) return -5;",
        "if (!ilookup5(o->nodeid, 0)) return -5;",
        "if (!({ struct inode *i = ilookup5(o->nodeid, 0); i; })) return -5;",
        "struct inode *i = ilookup5(o->nodeid, 0);"
        " if (i == held || raw()) return -5;",
        "struct req *r = of(o->nodeid); if (!r) return -5;",
        "struct req *r = again(o->nodeid); if (!r) return -5;",
        "struct file *file = fget(o->nodeid); if (file->mode & 1) return -5;",
        "conn->root = held; if (o->nodeid) conn->root = ilookup5(1, 0);"
        " struct file *file = fget(o->nodeid); if (!file) return -5;"}) {
    EXPECT_THAT(
        RowsIn(absl::StrCat(kOthers, "extern struct inode *held;"), asks),
        IsOkAndHolds(Contains(HasSubstr(" | then returns -EIO"))))
        << asks;
  }
  // Memory of a size is no answer to who has a number.
  for (std::string_view asks :
       {"struct req *r = make(o->nodeid); if (!r) return -5;",
        "struct req *r = made(o->nodeid); if (!r) return -5;",
        "struct req *r = reqs; if (!r) return -5;",
        "if (!({ struct inode *i = ilookup5(1, 0); out: i; })) return -5;",
        "struct file *file = fget(1); if (file->mode & 1) return -5;"}) {
    EXPECT_THAT(RowsIn(kOthers, asks), IsOkAndHolds(IsEmpty())) << asks;
  }
  // That there was no memory for what was found is no rule.
  EXPECT_THAT(
      RowsIn(kOthers,
             "struct inode *i = ilookup5(o->nodeid, 0); if (!i) return -12;"
             " if (i) return 0; else return -12;"),
      IsOkAndHolds(ElementsAre(Row("f asks `!i`"), Row("f asks `i`"))));
  EXPECT_THAT(
      RowsIn(kOthers,
             "struct inode *i = ilookup5(o->nodeid, 0); if (i) return raw();"
             " if (!i) { if (raw()) fuse_make_bad(i); return 0; }"
             " return 1;"),
      IsOkAndHolds(Contains(
          Row("f reply#1 if `i` | then goes on | else returns 0 or 1, and "
              "`i` may be bad"))));
}

// The code of a notification is the error of its header: dev.c's fuse_notify.
// Clang says that no path goes to the `default` of a `switch` that has each
// name of its enum, but the daemon may write any number.
TEST(RepliesTest, ACodeThatNoCaseIsRefused) {
  constexpr std::string_view kNotify =
      "enum code { ONE = 1, TWO }; static int notify(enum code code) {"
      " switch (code) { case ONE: return raw(); case TWO: return 0;"
      " default: break; } return -22; }";
  EXPECT_THAT(
      RowsOf(absl::StrCat(kNotify,
                          "int f(void) { struct fuse_out_header oh = {0};"
                          " return notify(oh.error); }")),
      IsOkAndHolds(ElementsAre(
          Row("notify reply#1 if `code` | `TWO`: returns 0 | `ONE`: goes on | "
              "else: returns -EINVAL"))));
  // An error that a function was given is that of an answer.
  EXPECT_THAT(RowsOf(absl::StrCat(kNotify,
                                  "int f(struct fuse_out_header *oh) {"
                                  " return notify(oh->error); }")),
              IsOkAndHolds(IsEmpty()));
}

// get_user's number, of an ioctl on /dev/fuse: there alone.
TEST(RepliesTest, ANumberOfAnIoctlIsTheDaemons) {
  constexpr std::string_view kIoctl =
      "\n#define get_user(n) asm(\"load\" : \"=a\"(err), \"=r\"(n))\n"
      "long f(void) { int fd; long err; get_user(fd);"
      " int other; asm(\"nop\" : \"=r\"(other)); if (other == 2) return -22;"
      " if (fd == 2) return -22; return 0; }";
  EXPECT_THAT(RowsOf(kIoctl), IsOkAndHolds(IsEmpty()));
  EXPECT_THAT(
      RowsOf(absl::StrCat("\n# 1 \"fs/fuse/dev.c\"\n", kIoctl)),
      IsOkAndHolds(ElementsAre(HasSubstr("f reply#1 if `fd == 2` | then"))));
}

// inode.c's fuse_iget keeps the generation in the VFS's inode, and
// fuse_get_dentry refuses another one. An object of any other struct of the
// kernel's own is made for a call.
TEST(RepliesTest, WhatIsKeptInAnObjectOfTheVfsIsFollowed) {
  for (std::string_view object : {"inode", "dentry", "super_block"}) {
    // super_block.s_iflags, which FUSE_ALLOW_IDMAP takes SB_I_NOIDMAP from.
    for (std::string_view stores :
         {"at->kept = o->nodeid;", "if (o->nodeid & 4) at->kept &= ~2;"}) {
      EXPECT_THAT(
          RowsIn(absl::Substitute(
                     "\n# 1 \"include/linux/fs.h\"\n"
                     "struct $0 { unsigned kept; }; extern struct $0 *at;\n"
                     "# 1 \"fs/fuse/inode.c\"\n"
                     "int next(void) { return at->kept != 3 ? -5 : 0; }",
                     object),
                 stores),
          IsOkAndHolds(Contains(HasSubstr(":next reply#1 if `at->kept != 3`"))))
          << object << stores;
    }
  }
  EXPECT_THAT(RowsIn("\n# 1 \"include/linux/fs.h\"\n"
                     "struct kiocb { unsigned kept; };"
                     " extern struct kiocb *at;\n"
                     "# 1 \"fs/fuse/inode.c\"\n"
                     "int next(void) { return at->kept != 3 ? -5 : 0; }",
                     "at->kept = o->nodeid;"),
              IsOkAndHolds(IsEmpty()));
}

// What is not followed, each a way for a rule to have no row (design: "The
// rules of a reply"): reply_rules_read.txt is for these.
TEST(RepliesTest, TheLimitsOfWhatIsFollowed) {
  constexpr std::string_view kOthers =
      "struct node { int mode; }; struct kept { struct inode *at;"
      " struct node *node; }; extern struct kept *kept;"
      "struct fuse_arg { unsigned size; }; extern struct fuse_arg *last;"
      "extern long vfs_setpos(unsigned long to); extern void put(int *to);";
  for (std::string_view body : {
           // A pointer kept in a struct of the kernel's own.
           "kept->at = ilookup5(o->nodeid, 0); if (is_old(kept->at)) return 1;",
           "kept->node = 0; if (kept->node->mode) return -5;",
           // A helper outside fs/fuse that refuses.
           "return vfs_setpos(o->nodeid);",
           // What is found by a value.
           "if (is_old(ilookup5(o->nodeid, 0))) return -5;",
           // A mask or a clamp that drops what the daemon said.
           "unsigned mode = o->attr.mode & 07777; raw(); return mode != 0;",
           "int n = o->attr.mode > 9 ? 9 : 1; raw(); return n != 0;",
           // An integer that is in no struct of the header, as an ioctl's.
           "int id = 0; put(&id); if (id <= 0) return -22;",
           // How long the last argument of an answer came out.
           "if (last->size > 4) return -5;",
       }) {
    absl::StatusOr<std::vector<std::string>> rows = RowsIn(kOthers, body);
    EXPECT_THAT(rows, IsOkAndHolds(Not(Contains(HasSubstr("| then returns")))))
        << body;
  }
}

// Who writes a struct of the header is said by its name, or by the list.
TEST(RepliesTest, AStructNobodyListedFails) {
  EXPECT_THAT(RowsOf("\n# 1 \"include/uapi/linux/fuse.h\"\n"
                     "struct fuse_new { int n; };"),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("who writes a struct fuse_new?")));
}

// v7.4's fuse_backing_create_in is an ioctl's: the daemon writes it.
TEST(RepliesTest, AStructThatIsCopiedInIsTheDaemons) {
  auto rows_with = [](std::string_view name,
                      std::string_view copies = "copy_from_user") {
    return RowsOf(absl::Substitute(
        "\n# 1 \"include/uapi/linux/fuse.h\"\n"
        "struct $0 { int fd; };\n"
        "# 1 \"fs/fuse/dev.c\"\n"
        "unsigned long $1(void *to, const void *from, unsigned long n);\n"
        "long fuse_dev_ioctl(void *argp) {\n"
        "  struct $0 map;\n"
        "  if ($1(&map, argp, sizeof(map))) return -14;\n"
        "  return 0;\n}\n",
        name, copies));
  };
  EXPECT_THAT(rows_with("fuse_new_in"),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("fuse_dev_ioctl copies a struct fuse_new_in "
                                 "in. Say it")));
  EXPECT_THAT(rows_with("fuse_backing_create_in"), IsOk());
  // include/linux/uaccess.h has more that do.
  for (std::string_view copies :
       {"copy_struct_from_user", "copy_from_user_nofault",
        "__copy_from_user"}) {
    EXPECT_THAT(rows_with("fuse_new_in", copies),
                StatusIs(absl::StatusCode::kFailedPrecondition))
        << copies;
  }
  EXPECT_THAT(rows_with("fuse_new_in", "copy_to_kernel"), IsOk());
  // One that gives it is not read, whatever it is of.
  for (std::string_view gives : {"memdup_user", "strndup_user"}) {
    EXPECT_THAT(
        RowsOf(absl::Substitute("void *$0(const void *from, unsigned long n);\n"
                                "void *f(void *argp) { return $0(argp, 8); }",
                                gives)),
        StatusIs(absl::StatusCode::kFailedPrecondition,
                 HasSubstr(absl::StrCat("f copies what ", gives, " gives"))));
  }
  EXPECT_THAT(RowsOf("void *kmemdup(const void *from, unsigned long n);\n"
                     "void *f(void *argp) { return kmemdup(argp, 8); }"),
              IsOk());
}

// What f refuses by but its `reply` rows, where it has `body`.
absl::StatusOr<std::string> RefusalsIn(std::string_view type,
                                       std::string_view body) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit = ParseUnit(
      absl::StrCat(
          kIncludes, kKernel,
          "struct fuse_conn { unsigned conn_error; };\n"
          "struct fuse_io_priv { int err; unsigned size; long long pos;"
          " struct inode *inode; };\n"
          "struct inode *find(void);\n"
          "_Bool IS_ERR(const void *ptr);\n"
          "struct ring { struct fuse_out_header h; struct time time;"
          " unsigned size; int (*by)(struct fuse_out_header *h); };\n"
          "int asks(struct fuse_out_header *h) { return -5; }\n"
          "size_t copy_from_user(void *to, const void *from, size_t n);\n"
          "void reads(int type, void *header) { copy_from_user(header, 0, 8); "
          "}\n"
          "void looks(const struct fuse_out_header *h);\n"
          "void drops(struct fuse_out_header *h) {"
          " char own[8]; copy_from_user(own, 0, 8); }\n"
          "void ends(struct ring *to, int error) {"
          " if (error > 1) to->h.error = -5;"
          " if (error) to->h.error = error; }\n"
          "void keeps(struct ring *to, int error) { to->size = error; }\n"
          "void changes(struct ring *to, int error) {"
          " error = -7; to->h.error = error; }\n"
          "#define wait_event_killable(c) "
          "({ int r = 0; if (!(c)) r = raw(); r; })\n",
          type,
          " f(struct fuse_entry_out *o, struct inode *inode,"
          " struct fuse_conn *fc, struct fuse_io_priv *io, int err)"
          " { ",
          body, " }"),
      {"-std=gnu11"}, "fs/fuse/dir.c", FilesOf(kX86));
  EXPECT_THAT(unit, IsOk());
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  ASSIGN_OR_RETURN(Replies replies, ReplyRows("k", contexts, "", {}, {}, {}));
  for (std::string_view row : replies.refusals) {
    if (absl::ConsumePrefix(&row, "k fs/fuse/dir.c:f refusals | ")) {
      return std::string(row);
    }
  }
  return "no row";
}

// dev.c's fuse_dev_do_write: the error is set before the condition, and every
// path ends at one `return`. What a listed condition only chooses between, as
// whether an answer is an interrupt's, refuses nothing.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, WhatRefusesButTheRowsIsSaid) {
  EXPECT_THAT(RefusalsIn("long", R"(
  err = -22;
  if (o->nodeid < 3 || o->nodeid > 9) goto out;
  err = raw();
  if (err) goto out;
  if (o->attr.size) {
    err = is_old(inode);
    goto out;
  }
  err = o->attr.mode ? -5 : 0;
out:
  return err ? err : 7;)"),
              IsOkAndHolds("by=reply#1,reply#3 | else returns 7 | else gives "
                           "what is_old returns, what raw returns"));
  EXPECT_THAT(RefusalsIn("int",
                         "if (o->nodeid) return -5;"
                         " if (o->attr.size) raw(); return 0;"),
              IsOkAndHolds("by=reply#1 | else none"));
  EXPECT_THAT(RefusalsIn("int", "if (o->nodeid) raw(); return 0;"),
              IsOkAndHolds("by=- | else none"));
  EXPECT_THAT(RefusalsIn("int", "raw(); return 0;"), IsOkAndHolds("no row"));
  EXPECT_THAT(
      RefusalsIn("int",
                 "if (o->nodeid > sizeof(inode && io)) return -5; return 0;"),
      IsOkAndHolds("by=reply#1 | else none"));
  // A condition within the other side leads to where this one does.
  EXPECT_THAT(RefusalsIn("int",
                         "err = -22; if (o->nodeid) { err = raw();"
                         " if (is_old(inode) && err < 0) return 0; }"
                         " return err;"),
              IsOkAndHolds("by=reply#1 | else returns 0 | else gives what raw "
                           "returns, what raw returns where that is no error"));
}

// A refusal that no row says, and one that a path comes to past a row.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, ARefusalThatNoRowSaysIsSaid) {
  constexpr std::string_view kAsks = "if (o->nodeid) return -5; ";
  for (auto [body, says] :
       std::vector<std::pair<std::string_view, std::string_view>>{
           // What is no error below 0 may still be one for another to find.
           {"err = raw(); if (err < 0) return 0; if (err) return -22;"
            " return 0;",
            "returns -EINVAL"},
           {"err = raw(); if (err < 0) return 0; return err;",
            "returns 0 | else gives what raw returns where that is no error"},
           {"err = raw(); if (err) return 0; return err;", "none"},
           {"err = raw(); if (!err) return 0; return err;",
            "returns 0 | else gives what raw returns"},
           // What it was given, where only one path has another.
           {"if (is_old(inode)) err = 0; return err;",
            "returns 0 | else gives `err`"},
           {"err += 1; return err;", "gives `err`"},
           {"return (err = raw());", "gives what raw returns"},
           {"err = -22; while (is_old(inode)) err = 0; return err;",
            "returns -EINVAL"},
           {"return err ?: 0;", "returns 0 | else gives `err`"},
           {"return !err ? err : -12;", "returns -ENOMEM"},
           {"int had = err; return raw() ? had : 0;",
            "returns 0 | else gives `err`"},
           {"return raw(), err;", "gives `err`"},
           {"return io->err = -12;",
            "returns -ENOMEM | else stores -ENOMEM in fuse_io_priv.err"},
           {"err = raw(); if (err < 3) return 0; return err;",
            "returns 0 | else gives what raw returns"},
           {"err = is_old(inode) ? -22 : 0; if (err < 0) return 0;"
            " return err;",
            "none"},
           {"err = raw(); if (err < 0) return 0; if (err < 0) return -12;"
            " return 0;",
            "none"},
           // The first part of a condition leads to the side at once.
           {"err = 1; return is_old(inode) && err ? 0 : -12;",
            "returns -ENOMEM"},
           // What a cast leaves of a number says nothing of the rest of it.
           {"if ((unsigned char)err) return 0; return err;",
            "returns 0 | else gives `err`"},
           {"if ((long)err) return 0; return err;", "none"},
           {"if ((long)(unsigned)err < 0) return 0; return err;",
            "returns 0 | else gives `err`"},
           {"unsigned char low = (unsigned char)-256;"
            " if (low) return 0; return -12;",
            "returns -ENOMEM"},
           {"_Bool has = 2; if (has) return 0; return -12;", "none"},
           {"_Bool has = io; return has ? is_old(inode) : -12;",
            "returns -ENOMEM | else gives what is_old returns"},
           {"unsigned long big = (unsigned long)-22;"
            " return big ? 0 : -12;",
            "returns -ENOMEM"},
           // dev.c's `return err ? err : nbytes`: the same error again.
           {"err = is_old(inode) ? -22 : 0; return err ? err : sizeof(int);",
            "returns -EINVAL"},
           {"err = raw(); if (err < 0) return 0; return (unsigned char)err;",
            "returns 0 | else gives what raw returns"},
           {"unsigned long big = 18446744073709551615ul;"
            " return big ? -12 : 0;",
            "returns -ENOMEM"},
           {"struct inode *found = find(); if ((long)found) return 0;"
            " return found ? -5 : is_old(inode);",
            "returns 0 | else gives what is_old returns"},
       }) {
    EXPECT_THAT(RefusalsIn("int", absl::StrCat(kAsks, body)),
                IsOkAndHolds(absl::StrCat("by=reply#1 | else ", says)))
        << body;
  }
  // Before the answer is asked: after it, it is asked because of the answer.
  for (auto [body, says] :
       std::vector<std::pair<std::string_view, std::string_view>>{
           {"if (is_old(inode)) return -12; ", "returns -ENOMEM"},
           {"if (is_old(inode)) fuse_make_bad(inode); ", "`inode` may be bad"},
       }) {
    EXPECT_THAT(RefusalsIn("int", absl::StrCat(body, kAsks, "return 0;")),
                IsOkAndHolds(absl::StrCat("by=reply#1 | else ", says)))
        << body;
  }
}

// dir.c's fuse_valid_size, where a 0 refuses, and a vm_fault_t, where no error
// is below 0: the function that says it knows not which of them does.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, OneOfSeveralNumbersMayRefuse) {
  constexpr std::string_view kAsks = "if (o->attr.size) raw(); ";
  EXPECT_THAT(RefusalsIn("_Bool", absl::StrCat(kAsks, "return 1;")),
              IsOkAndHolds("by=- | else none"));
  // What it says of the answer has a row, which is all that there is to say.
  EXPECT_THAT(RefusalsIn("_Bool", "return o->attr.size > 9;"),
              IsOkAndHolds("no row"));
  EXPECT_THAT(
      RefusalsIn("_Bool", absl::StrCat(kAsks, "return o->attr.size > 9;")),
      IsOkAndHolds("by=- | else gives `o->attr.size > 9`"));
  EXPECT_THAT(
      RefusalsIn("_Bool",
                 absl::StrCat(kAsks, "if (is_old(inode)) return 0; return 1;")),
      IsOkAndHolds("by=- | else returns 0 or 1"));
  EXPECT_THAT(
      RefusalsIn("unsigned",
                 absl::StrCat(kAsks, "return is_old(inode) ? 2 : 512;")),
      IsOkAndHolds("by=- | else returns 2 or 512"));
  EXPECT_THAT(RefusalsIn("unsigned",
                         "if (o->nodeid) return -5; if (err) return 2;"
                         " return raw();"),
              IsOkAndHolds("by=reply#1 | else returns 2 | else gives what raw "
                           "returns"));
}

// dev.c's `req->out.h.error = -EIO`, and file.c's `io->err = io->err ?: err`.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, AnErrorThatIsStoredIsSaid) {
  for (auto [body, says] :
       std::vector<std::pair<std::string_view, std::string_view>>{
           {"io->err = -5;", "stores -EIO in fuse_io_priv.err"},
           {"io->err = raw();", "stores what raw returns in fuse_io_priv.err"},
           {"io->err = io->err ?: err;",
            "stores `err` or `io->err` in fuse_io_priv.err"},
           {"*(&io->err + 1) = -5;", "stores -EIO in `*(&io->err + 1)`"},
           {"io->inode = ERR_PTR(-5);", "stores -EIO in fuse_io_priv.inode"},
           {"io->inode = find();",
            "stores what find returns in fuse_io_priv.inode"},
           {"io->inode = inode; io->inode = (void *)16ul;", "none"},
           {"io->size = raw(); io->pos = raw();", "none"},
           // The daemon's number, which has no sign, and a truth.
           {"io->err = o->attr.mode; io->err = err > 3;", "none"},
           {"err = raw(); if (err >= 0) return 0; io->err = err;",
            "stores what raw returns in fuse_io_priv.err"},
           {"err = raw(); if (err < 0) return 0; io->err = err;", "none"},
           {"struct inode *found = find(); if (IS_ERR(found)) return 0;"
            " io->inode = found;",
            "none"},
           {"struct inode *found = find(); if (!IS_ERR(found)) return 0;"
            " io->inode = found;",
            "stores what find returns in fuse_io_priv.inode"},
       }) {
    EXPECT_THAT(RefusalsIn("int", absl::StrCat("if (o->nodeid) return -5; ",
                                               body, " return 0;")),
                IsOkAndHolds(absl::StrCat("by=reply#1 | else ", says)))
        << body;
  }
}

// dev.c's `req->out.h = oh`, and dev_uring.c's, which asks only then.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, AStructThatIsStoredIsAStoreInEachOfItsFields) {
  constexpr std::string_view kStored =
      "stores `error` of `oh` in fuse_out_header.error";
  std::string asked = absl::StrCat(kStored, " where not `oh.error > 0`");
  std::string from = "stores `err` of `*from` in fuse_io_priv.err";
  for (const auto &[body, says] :
       std::vector<std::pair<std::string_view, std::string>>{
           {"to->h = oh;", std::string(kStored)},
           {"if (oh.error <= -512 || oh.error > 0) return -22;"
            " if (oh.len > 9 || to->h.error) return -22; to->h = oh;",
            absl::StrCat(kStored,
                         " where not `oh.error <= -512`, not `oh.error > 0`")},
           {"if (oh.error == -ENOENT) to->h = oh;",
            absl::StrCat(kStored, " where `oh.error == -ENOENT`")},
           // Not each path was asked, or it was no question of yes or no.
           {R"(asm goto("" : : "r"(oh.error) : : out); to->h = oh; out:;)",
            std::string(kStored)},
           {"switch (oh.error) { case -5: to->h = oh; }", std::string(kStored)},
           {"if (oh.len && oh.error > 0) return -22; to->h = oh;",
            std::string(kStored)},
           {"if (oh.error > 0) {} while (1) { to->h = oh; return 0; }",
            std::string(kStored)},
           // It may be another number by then.
           {"if (oh.error > 0) return -22; oh.error = err; to->h = oh;",
            std::string(kStored)},
           {"if (oh.error > 0) return -22; oh.error++; to->h = oh;",
            std::string(kStored)},
           {"if (oh.error > 0) return -22; copy_from_user(&oh.error, 0, 4);"
            " to->h = oh;",
            std::string(kStored)},
           {R"(if (oh.error > 0) return -22; asm("" : "=r"(oh.error));)"
            " to->h = oh;",
            std::string(kStored)},
           {"int *p = &oh.error; if (oh.error > 0) return -22; *p = err;"
            " to->h = oh;",
            std::string(kStored)},
           {"if (oh.error > 0) return -22;"
            " while (raw()) { to->h = oh; oh.error = err; }",
            std::string(kStored)},
           {"to[raw()].h = oh;", std::string(kStored)},
           {"if (oh.error++ > 0) return -22; to->h = oh;",
            std::string(kStored)},
           {"if (oh.error > 0) return -22;"
            " { struct fuse_out_header oh = {0}; to->h = oh; }",
            std::string(kStored)},
           // It may not.
           {"copy_from_user(&oh, 0, 8); if (oh.error > 0) return -22;"
            " to->h = oh;",
            asked},
           {"while (raw()) { if (oh.error > 0) return -22; to->h = oh;"
            " oh.error = err; }",
            asked},
           {"int *p = &to->h.error; if (oh.error > 0) return -22;"
            " if (oh.len) { oh.error = err; return 0; }"
            " if (!time.at) drops(&to->h); to->h = oh;",
            asked},
           {"goto check; store: to->h = oh; return 0;"
            " check: if (oh.error > 0) return -22; goto store;",
            asked},
           // The same of what is in no variable of the function.
           {"extern struct fuse_io_priv *from; if ((*from).err) return 0;"
            " err = 1; *io = *from;",
            absl::StrCat(from, " where not `(*from).err`")},
           {"extern struct fuse_io_priv *from; if ((*from).err) return 0;"
            " raw(); *io = *from;",
            from},
           {"extern struct fuse_io_priv *from; if ((*from).err) return 0;"
            " to->size = 1; *io = *from;",
            from},
           // Who is given it then, on each path or on one.
           {"to->h = oh; if (oh.len) asks(&to->h);",
            absl::StrCat(kStored, ", then asks may be given it")},
           {"to->h = oh; to++; asks(&to->h);",
            absl::StrCat(kStored, ", then asks may be given it")},
           {"to->h = oh; memchr(&to, 0, 8); asks(&to->h);",
            absl::StrCat(kStored, ", then asks may be given it")},
           {"to++; to->h = oh; to->size = 1; raw(); asks(&to->h); to++;",
            absl::StrCat(kStored, ", then asks is given it")},
           {"extern struct { struct ring *at; } *in; in->at->h = oh;"
            " in->at = to; asks(&in->at->h);",
            absl::StrCat(kStored, ", then asks may be given it")},
           {"struct { struct ring *at; } in = {to}; in.at->h = oh; raw();"
            " asks(&in.at->h);",
            absl::StrCat(kStored, ", then asks may be given it")},
           {"kept->h = oh; raw(); asks(&kept->h);",
            absl::StrCat(kStored, ", then asks may be given it")},
           {"extern struct { struct ring *at; } *in; in->at->h = oh; err = 1;"
            " asks(&in->at->h);",
            absl::StrCat(kStored, ", then asks is given it")},
           {"if (oh.len) to->h = oh; else err = asks(&to->h);",
            std::string(kStored)},
           {"to->h = oh; err = sizeof(asks(&to->h));", std::string(kStored)},
           {"goto store; give: asks(&to->h); return 0;"
            " store: to->h = oh; goto give;",
            absl::StrCat(kStored, ", then asks is given it")},
           {"to->h = oh; err = asks(&to->h); changes(to, err);",
            absl::StrCat(kStored, ", then asks is given it")},
           {"asks(&to->h); to->h = oh; asks(&oh); asks(0); err = asks(&to->h);"
            " ends(to, 1); ends(to, err); keeps(to, err); ERR_PTR(err);",
            absl::StrCat(kStored,
                         ", then asks is given it, and ends may store "
                         "what that returns over it")},
           {"to->h = oh; to->by(&to->h);",
            absl::StrCat(kStored, ", then `to->by` is given it")},
           {"copy_from_user(&to->h, 0, 8);",
            "stores `error` of what copy_from_user copies in "
            "fuse_out_header.error"},
           {"reads(1, &to->h);",
            "stores `error` of what reads copies in fuse_out_header.error"},
           {"extern struct fuse_io_priv *from; *io = *from;", from},
           {"copy_from_user(&oh, 0, 8); copy_from_user(buffer, 0, 8);"
            " oh = to->h; to->time = time; to->size = oh.len;"
            " drops(&to->h); reads(1, &oh); asks(&to->h);"
            " looks(&to->h);",
            "none"},
       }) {
    absl::StatusOr<std::string> row = RefusalsIn(
        "int", absl::StrCat("extern struct ring *kept; struct ring *to = kept;"
                            " struct fuse_out_header oh = {0};"
                            " extern struct time time; extern char buffer[8];"
                            " if (o->nodeid) return -5; ",
                            body, " return 0;"));
    EXPECT_THAT(row, IsOkAndHolds(EndsWith(absl::StrCat("| else ", says))))
        << body;
  }
  // A name in it that each architecture has a value of its own for.
  EXPECT_THAT(
      WholeRowsOf("struct fuse_io_priv { int err; };"
                  "extern struct fuse_io_priv *from, *io;"
                  "int f(struct fuse_entry_out *o) { if (o->nodeid) return -5;"
                  " if ((*from).err == PAGE_SIZE) *io = *from; return 0; }",
                  {}, {}),
      IsOkAndHolds(Contains("k value PAGE_SIZE | 4096")));
}

// inode.c's process_init_reply, and a `switch`.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RepliesTest, AFunctionWithNoValueRefusesByWhatItDoes) {
  EXPECT_THAT(
      RefusalsIn("void",
                 "_Bool ok = 1; if (o->nodeid > 7) ok = 0;"
                 " if (o->attr.size) raw(); if (!ok) fc->conn_error = 1;"
                 " raw();"),
      IsOkAndHolds("by=reply#1,reply#2 | else none"));
  EXPECT_THAT(
      RefusalsIn("void",
                 "_Bool ok = 1; if (is_old(inode)) ok = 0;"
                 " if (!ok) fc->conn_error = 1;"
                 " if (o->nodeid > 7) fc->conn_error = 1; raw();"),
      IsOkAndHolds("by=reply#1 | else the connection may have an error"));
  // An abort of what was killed refuses no answer.
  EXPECT_THAT(RefusalsIn("void",
                         "if (o->nodeid > 7) fc->conn_error = 1;"
                         " err = wait_event_killable(raw()); if (!err) return;"
                         " fc->conn_error = 1;"),
              IsOkAndHolds("by=reply#1 | else none"));
  EXPECT_THAT(RefusalsIn("int",
                         "switch (o->attr.mode) { case 1: return 0;"
                         " case 2: return -5; default: return -22; }"),
              IsOkAndHolds("by=reply#1 | else none"));
}

}  // namespace
}  // namespace dcfs

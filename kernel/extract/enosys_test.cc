// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the kernel makes of ENOSYS as an answer (enosys.h), of a small dir.c
// with the shapes of the kernels' own, and of one change of it at a time.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
#include "kernel/extract/enosys.h"

#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/opcodes.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/VirtualFileSystem.h"

namespace dcfs {
namespace {

using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::HasSubstr;
using ::testing::Not;

constexpr std::string_view kErrors = R"(
#define EPERM 1
#define EAGAIN 11
#define ENOTTY 25
#define ENOSYS 38
#define EOPNOTSUPP 95
)";

constexpr std::string_view kTypes = R"(
#include </include/uapi/asm-generic/errno.h>
typedef unsigned int u32;
typedef unsigned long u64;
int ask(void);
void look(void *p);
_Bool IS_ERR(const void *p);
long PTR_ERR(const void *p);
void *ERR_PTR(long error);
enum fuse_opcode {
  FUSE_GETATTR = 3, FUSE_FSYNC = 20, FUSE_ACCESS = 34, FUSE_IOCTL = 39,
  FUSE_COPY = 47, FUSE_SYNCFS = 50, FUSE_STATX = 52, FUSE_COPY_64 = 53
};
struct fuse_out_header { u32 len; int error; u64 unique; };
struct fuse_ioctl_out { int result; };
struct fuse_in_arg { unsigned size; const void *value; };
struct fuse_args { u64 nodeid; u32 opcode; struct fuse_in_arg in_args[4]; };
struct fuse_conn {
  unsigned no_access:1; unsigned no_fsync:1; unsigned no_statx:1;
  unsigned no_copy:1; unsigned no_copy_64:1; unsigned sync_fs:1;
  unsigned no_interrupt:1;
};
struct inode { struct fuse_conn *fc; };
long fuse_simple_request(struct fuse_args *args);
)";

// As fuse_access.
constexpr std::string_view kAccess = R"(
int fuse_access(struct inode *inode, int mask) {
  struct fuse_conn *fc = inode->fc;
  struct fuse_args args = {};
  int err;
  if (fc->no_access) return 0;
  args.opcode = FUSE_ACCESS;
  err = fuse_simple_request(&args);
  if (err == -ENOSYS) {
    fc->no_access = 1;
    err = 0;
  }
  return err;
}
)";

// As fuse_link, whose error comes by a pointer.
constexpr std::string_view kPointer = R"(
static void *entry(void) {
  struct fuse_args args = {};
  int err;
  args.opcode = FUSE_ACCESS;
  err = fuse_simple_request(&args);
  return err ? ERR_PTR(err) : (void *)0;
}
int fuse_access(struct inode *inode, int mask) {
  int err;
  if (inode->fc->no_access) goto out;
  err = PTR_ERR(entry());
  if (err == -ENOSYS) inode->fc->no_access = 1;
out:
  if (inode->fc->no_access) return -EPERM;
  return err;
}
)";

// As fuse_update_get_attr.
constexpr std::string_view kStatx = R"(
int fuse_update_get_attr(struct inode *inode, u32 mask) {
  struct fuse_conn *fc = inode->fc;
  int err;
retry:
  if (fc->no_statx) mask = 7;
  look(inode);
  if (!fc->no_statx && mask) {
    struct fuse_args args = {};
    args.opcode = FUSE_STATX;
    err = fuse_simple_request(&args);
    if (err == -ENOSYS) {
      fc->no_statx = 1;
      goto retry;
    }
  } else {
    struct fuse_args args = {};
    args.opcode = FUSE_GETATTR;
    err = fuse_simple_request(&args);
  }
  return err;
}
)";

// As __fuse_copy_file_range.
constexpr std::string_view kCopy = R"(
long fuse_copy_file_range(struct inode *inode) {
  struct fuse_conn *fc = inode->fc;
  struct fuse_args args = {};
  long err;
  if (fc->no_copy) return -EOPNOTSUPP;
  args.opcode = FUSE_COPY_64;
  if (fc->no_copy_64) {
fallback:
    args.opcode = FUSE_COPY;
  }
  err = fuse_simple_request(&args);
  if (err == -ENOSYS) {
    if (args.opcode == FUSE_COPY) {
      fc->no_copy = 1;
      err = -EOPNOTSUPP;
    } else {
      fc->no_copy_64 = 1;
      goto fallback;
    }
  }
  return err;
}
)";

// As fuse_sync_fs, and what says that the daemon has it.
constexpr std::string_view kSync = R"(
int fuse_sync_fs(struct fuse_conn *fc) {
  struct fuse_args args = {};
  int err;
  if (!fc->sync_fs) return 0;
  args.opcode = FUSE_SYNCFS;
  err = fuse_simple_request(&args);
  if (err != -ENOSYS) return err;
  fc->sync_fs = 0;
  return 0;
}
void process_init_reply(struct fuse_conn *fc) { fc->sync_fs = 1; }
)";

// As fuse_send_ioctl.
constexpr std::string_view kIoctl = R"(
static long fuse_send_ioctl(struct fuse_args *args, struct fuse_ioctl_out *out) {
  long ret = fuse_simple_request(args);
  if (ret == -ENOSYS) ret = -ENOTTY;
  if (ret >= 0 && out->result == -ENOSYS) out->result = -ENOTTY;
  return ret;
}
long fuse_do_ioctl(struct fuse_ioctl_out *out) {
  struct fuse_args args = {};
  args.opcode = FUSE_IOCTL;
  return fuse_send_ioctl(&args, out);
}
)";

// As fuse_dev_do_write and request_wait_answer.
constexpr std::string_view kWrite = R"(
long fuse_dev_do_write(struct fuse_conn *fc, struct fuse_out_header *copied) {
  struct fuse_out_header oh = *copied;
  long err = 0;
  if (oh.unique & 1) {
    if (ask()) err = -EPERM;
    else if (oh.error == -ENOSYS) fc->no_interrupt = 1;
    else if (oh.error == -EAGAIN) err = ask();
  }
  return err;
}
void request_wait_answer(struct fuse_conn *fc) {
  if (!fc->no_interrupt) look(fc);
}
)";

std::vector<std::string> RowsOfText(std::string_view text) {
  auto files = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
  files->addFile("/include/uapi/asm-generic/errno.h", /*ModificationTime=*/0,
                 llvm::MemoryBuffer::getMemBufferCopy(kErrors));
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(text, {"-std=gnu11"}, "fs/fuse/dir.c", files);
  if (!unit.ok()) {
    return {unit.status().ToString()};
  }
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  absl::StatusOr<std::vector<Opcode>> opcodes = DeclaredOpcodes("k", contexts);
  if (!opcodes.ok()) {
    return {opcodes.status().ToString()};
  }
  constexpr std::string_view kVia = "#1 derived | via=fuse_simple_request";
  std::vector<std::string> requests = {
      absl::StrCat("k fs/fuse/dir.c:fuse_access", kVia,
                   " | op=34[FUSE_ACCESS]"),
      absl::StrCat("k fs/fuse/dir.c:fuse_update_get_attr", kVia,
                   " | op=52[FUSE_STATX]"),
      absl::StrCat("k fs/fuse/dir.c:fuse_copy_file_range", kVia,
                   " | op=53[FUSE_COPY_64]"),
      absl::StrCat("k fs/fuse/dir.c:fuse_copy_file_range", kVia,
                   " | op=47[FUSE_COPY]"),
      absl::StrCat("k fs/fuse/dir.c:fuse_sync_fs", kVia,
                   " | op=50[FUSE_SYNCFS]"),
      absl::StrCat("k fs/fuse/dir.c:fuse_send_ioctl", kVia,
                   " | caller=fs/fuse/dir.c:fuse_do_ioctl#1"
                   " | op=39[FUSE_IOCTL]")};
  if (absl::StrContains(text, "int second(void)")) {
    requests.push_back(
        absl::StrCat("k fs/fuse/dir.c:second", kVia, " | op=34[FUSE_ACCESS]"));
  }
  return EnosysRows("k", contexts, "", requests, *opcodes);
}

std::vector<std::string> AllRowsOf(std::string_view code) {
  return RowsOfText(absl::StrCat(kTypes, code));
}

// `rows` but for the one of what nobody asks of, which each has.
std::vector<std::string> WithoutThat(std::vector<std::string> rows) {
  std::erase_if(rows, [](std::string_view row) {
    return absl::StrContains(row, " asked by nobody ");
  });
  return rows;
}

std::vector<std::string> RowsOf(std::string_view code) {
  return WithoutThat(AllRowsOf(code));
}

// The same with `to` for `from`, or what is wrong with that.
std::vector<std::string> RowsWith(std::string_view code, std::string_view from,
                                  std::string_view to) {
  std::string text = absl::StrCat(kTypes, code);
  std::string changed = absl::StrReplaceAll(text, {{from, to}});
  return changed == text
             ? std::vector{absl::StrCat("nothing is changed: ", from)}
             : WithoutThat(RowsOfText(changed));
}

TEST(EnosysTest, ARequestThatIsSentNoMore) {
  EXPECT_THAT(RowsOf(kAccess),
              ElementsAre("k enosys fs/fuse/dir.c:fuse_access | FUSE_ACCESS | "
                          "sent no more, by fuse_conn.no_access=1 | then "
                          "returns 0 | later returns 0"));
  EXPECT_THAT(RowsOf(kPointer),
              ElementsAre("k enosys fs/fuse/dir.c:fuse_access | FUSE_ACCESS | "
                          "sent no more, by fuse_conn.no_access=1 | then "
                          "returns -1 | later returns -1"));
}

TEST(EnosysTest, AnotherRequestIsSentInstead) {
  EXPECT_THAT(
      RowsOf(kStatx),
      ElementsAre("k enosys fs/fuse/dir.c:fuse_update_get_attr | FUSE_STATX | "
                  "sent no more, by fuse_conn.no_statx=1 | then sends "
                  "FUSE_GETATTR | later sends FUSE_GETATTR"));
  EXPECT_THAT(
      RowsOf(kCopy),
      ElementsAre("k enosys fs/fuse/dir.c:fuse_copy_file_range | FUSE_COPY | "
                  "sent no more, by fuse_conn.no_copy=1 | then returns "
                  "-EOPNOTSUPP | later returns -EOPNOTSUPP",
                  "k enosys fs/fuse/dir.c:fuse_copy_file_range | FUSE_COPY_64 "
                  "| sent no more, by fuse_conn.no_copy_64=1 | then sends "
                  "FUSE_COPY | later sends FUSE_COPY"));
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(EnosysTest, WhoIsNotCalledMayNameIt) {
  std::string none = "static inline int none(void) { return -ENOSYS; }";
  EXPECT_THAT(RowsOf(absl::StrCat(kAccess, none)),
              ElementsAreArray(RowsOf(kAccess)));
  for (std::string_view asks :
       {"int asks(void) { return none(); }", "int (*asks)(void) = none;"}) {
    EXPECT_THAT(RowsOf(absl::StrCat(kAccess, none, asks)),
                Contains(HasSubstr("it names ENOSYS in another way")))
        << asks;
  }
}

TEST(EnosysTest, WhatIsReturnedMayBeAnything) {
  EXPECT_THAT(RowsWith(kAccess, "err = 0;", "err = ask();"),
              ElementsAre(HasSubstr("| then goes on | later returns 0")));
}

// As the kernels before 6.18.63 and 7.3.4 write it: where another thread had
// ENOSYS for FUSE_COPY_64 since this one sent its own, that is taken for one of
// FUSE_COPY.
TEST(EnosysTest, AnotherThreadMaySetAFieldBetweenTwoLooks) {
  EXPECT_THAT(
      RowsWith(kCopy, "args.opcode == FUSE_COPY)", "fc->no_copy_64)"),
      ElementsAre(HasSubstr("| FUSE_COPY | sent no more, by "
                            "fuse_conn.no_copy=1 | then returns -EOPNOTSUPP | "
                            "later returns -EOPNOTSUPP"),
                  HasSubstr("| FUSE_COPY_64 | sent no more, by "
                            "fuse_conn.no_copy=1 or fuse_conn.no_copy_64=1 | "
                            "then sends FUSE_COPY, or returns -EOPNOTSUPP | "
                            "later sends FUSE_COPY, or returns -EOPNOTSUPP")));
}

TEST(EnosysTest, WhatElseSetsTheFieldIsSaid) {
  EXPECT_THAT(RowsOf(kSync),
              ElementsAre("k enosys fs/fuse/dir.c:fuse_sync_fs | FUSE_SYNCFS | "
                          "sent no more, by fuse_conn.sync_fs=0 | then returns "
                          "0 | later returns 0 | "
                          "set by=fs/fuse/dir.c:process_init_reply"));
}

TEST(EnosysTest, ARequestThatIsSentAgain) {
  EXPECT_THAT(
      RowsOf(kIoctl),
      ElementsAre("k enosys fs/fuse/dir.c:fuse_send_ioctl | FUSE_IOCTL | sent "
                  "again | then returns -ENOTTY",
                  "k enosys fs/fuse/dir.c:fuse_send_ioctl | `out->result == "
                  "-ENOSYS` | after asking `ret >= 0` | then `out->result = "
                  "-ENOTTY`"));
}

TEST(EnosysTest, AnInterruptThatIsAnswered) {
  EXPECT_THAT(
      RowsOf(kWrite),
      ElementsAre("k enosys fs/fuse/dir.c:fuse_dev_do_write | `oh.error == "
                  "-ENOSYS` | after asking `oh.unique & 1` | then "
                  "`fc->no_interrupt = 1` | "
                  "asked by=fs/fuse/dir.c:request_wait_answer"));
}

TEST(EnosysTest, OneThatNobodyAsksForIsAnErrorLikeAnyOther) {
  EXPECT_THAT(
      AllRowsOf(kIoctl),
      Contains("k enosys asked by nobody | "
               "FUSE_ACCESS,FUSE_COPY,FUSE_COPY_64,FUSE_STATX,FUSE_SYNCFS | "
               "sent again"));
}

// What the kernel writes another way is the same.
TEST(EnosysTest, AnotherWayToWriteItIsTheSame) {
  for (const auto &[code, from, to] :
       std::vector<std::tuple<std::string_view, std::string, std::string>>{
           {kAccess, "if (err == -ENOSYS) {", "if (!(err != -ENOSYS)) {"},
           {kAccess, "if (err == -ENOSYS) {",
            "if (err < 0 && err == -ENOSYS) {"},
           {kAccess, "if (fc->no_access) return 0;",
            "_Bool no = fc->no_access || !mask; if (no) return 0;"},
           {kAccess, "unsigned no_access:1;", "signed no_access:2;"},
           {kAccess, "err = 0;", "err = (ask(), 0);"},
           {kPointer, "return err ? ERR_PTR(err) : (void *)0;",
            "return ERR_PTR(err);"},
       }) {
    EXPECT_EQ(RowsWith(code, from, to), RowsOf(code)) << to;
  }
}

// What is not followed is no row that says something.
TEST(EnosysTest, WhatIsNotKnownIsRefused) {
  for (const auto &[code, from, to, why] : std::vector<
           std::tuple<std::string_view, std::string, std::string, std::string>>{
           {kAccess, "if (fc->no_access) return 0;", "",
            "it may send FUSE_ACCESS again, and not have asked "
            "`fuse_conn.no_access=1`"},
           {kAccess, "if (fc->no_access) return 0;",
            "if (!fc->no_access) return 0;", "it may send FUSE_ACCESS again"},
           {kAccess, "err = fuse_simple_request(&args);",
            "again: err = fuse_simple_request(&args);"
            "if (err == -ENOSYS) { fc->no_access = 1; goto again; }",
            "it sends FUSE_ACCESS again at once"},
           {kAccess, "args.opcode = FUSE_ACCESS;", "args.opcode = ask();",
            "it sets `fuse_conn.no_access=1` for a request that is not known"},
           {kAccess, "if (err == -ENOSYS) {",
            "switch (err) { case -ENOSYS: fc->no_access = 1; return 0; }"
            "if (err == -ENOSYS) {",
            "it names ENOSYS in another way"},
           {kAccess, "err == -ENOSYS", "-ENOSYS == err",
            "it names ENOSYS in another way"},
           {kAccess, "err == -ENOSYS", "-err == ENOSYS",
            "it names ENOSYS in another way"},
           {kAccess, "if (err == -ENOSYS) {",
            "int target = -ENOSYS; if (err == target) {",
            "it names ENOSYS in another way"},
           {kAccess, "if (err == -ENOSYS) {",
            "if (mask) return -ENOSYS; if (err == -ENOSYS) {",
            "it names ENOSYS in another way"},
           {kAccess, "err = fuse_simple_request(&args);",
            "err = fuse_simple_request(&args); look(&err);",
            "it asks for ENOSYS what others may have stored"},
           {kAccess, "fc->no_access = 1;", "if (mask) fc->no_access = 1;",
            "paths differ in what they set for FUSE_ACCESS"},
           {kAccess, "fc->no_access = 1;",
            "fc->no_access = 1; fc->no_fsync = 1;",
            "paths differ in what they set for FUSE_ACCESS"},
           {kAccess, "fc->no_access = 1;", "fc->no_access = mask;",
            "it sets `fuse_conn.no_access`, and no ENOSYS says to what"},
           {kAccess, "if (err == -ENOSYS) {", "if (err == -ENOSYS || mask) {",
            "it sets `fuse_conn.no_access`, and no ENOSYS says to what"},
           {kAccess, "err = fuse_simple_request(&args);",
            "err = fuse_simple_request(&args); err = ask();",
            "no request has the answer that it asks: `err == -ENOSYS`"},
           {kAccess, "args.opcode = FUSE_ACCESS;",
            "args.opcode = ask(); fuse_simple_request(&args);"
            "args.opcode = FUSE_ACCESS;",
            "it may send FUSE_ACCESS again"},
           {kAccess, "args.opcode = FUSE_ACCESS;",
            "fuse_simple_request(0);"
            "args.opcode = FUSE_ACCESS;",
            "it sends what is not known"},
           {kIoctl, "out->result == -ENOSYS", "out->result != -ENOSYS",
            "nothing is stored after `out->result != -ENOSYS`"},
           {kIoctl, "ret >= 0 && out", "ret >= 0 || out",
            "nothing is stored after `out->result == -ENOSYS`"},
           {kIoctl, "out->result = -ENOTTY;", "look(out);",
            "nothing is stored after `out->result == -ENOSYS`"},
       }) {
    EXPECT_THAT(RowsWith(code, from, to),
                Contains(AllOf(HasSubstr(" not derived: what it does after an "
                                         "ENOSYS: "),
                               HasSubstr(why))))
        << to;
  }
}

// What another function does after an ENOSYS is in no row: not that it stops
// the request, nor anything else.
TEST(EnosysTest, WhatIsCalledAfterAnEnosysIsRefused) {
  std::string code = absl::StrCat(
      "static void stop(struct fuse_conn *fc) { fc->no_access = 1; }"
      "static void stop_by(struct fuse_conn *fc) { stop(fc); }",
      kAccess, kWrite);
  for (std::string_view stops : {"stop", "stop_by"}) {
    EXPECT_THAT(
        RowsWith(code, "fc->no_access = 1;\n", absl::StrCat(stops, "(fc);\n")),
        Contains(HasSubstr(absl::StrCat(
            "fuse_access not derived: what it does after an ENOSYS: ", stops,
            ", which it calls then, changes `fuse_conn.no_access`"))));
  }
  EXPECT_THAT(
      RowsWith(code, "fc->no_interrupt = 1;",
               "{ fc->no_interrupt = 1; stop(fc); }"),
      Contains(HasSubstr("fuse_dev_do_write not derived: what it does after an "
                         "ENOSYS: stop, which it calls then, changes "
                         "`fuse_conn.no_access`")));
  // One that sends a request has rows of its own.
  EXPECT_THAT(RowsWith(absl::StrCat(kSync, kAccess), "err = 0;",
                       "err = fuse_sync_fs(fc);"),
              Not(Contains(HasSubstr("which it calls then"))));
}

// Whoever asks for the request beside the one that asks for ENOSYS may send it
// again.
TEST(EnosysTest, AnotherSenderIsRefused) {
  constexpr std::string_view kShared = R"(
static int send(void) {
  struct fuse_args args = {};
  args.opcode = FUSE_ACCESS;
  return fuse_simple_request(&args);
}
int fuse_flush(struct fuse_conn *fc) {
  int err;
  if (fc->no_access) return 0;
  err = send();
  if (err == -ENOSYS) { fc->no_access = 1; err = 0; }
  return err;
}
int other(void) { return send(); }
)";
  EXPECT_THAT(RowsOf(absl::StrReplaceAll(kShared, {{"send(", "fuse_access("}})),
              ElementsAre(HasSubstr("FUSE_ACCESS is sent by others too: "
                                    "fs/fuse/dir.c:other")));
  EXPECT_THAT(
      RowsOf(absl::StrReplaceAll(kShared,
                                 {{"send(", "fuse_access("},
                                  {"int other(void) { return send(); }", ""}})),
      ElementsAre(HasSubstr("fuse_flush | FUSE_ACCESS | sent no more")));
  // One that a table has is called from outside, whoever else calls it.
  EXPECT_THAT(
      RowsOf(absl::StrReplaceAll(
          kShared,
          {{"send(", "fuse_access("},
           {"int other(void) { return send(); }",
            "struct operations { int (*access)(void); };"
            "const struct operations all = { .access = fuse_access };"}})),
      ElementsAre(HasSubstr("FUSE_ACCESS is sent by others too: "
                            "fs/fuse/dir.c:fuse_access")));
  EXPECT_THAT(RowsOf(absl::StrCat(kAccess, R"(
int second(void) {
  struct fuse_args args = {};
  args.opcode = FUSE_ACCESS;
  return fuse_simple_request(&args);
}
)")),
              Contains(HasSubstr("FUSE_ACCESS is sent by others too: "
                                 "fs/fuse/dir.c:second")));
}

// A callee that is given the opcode.
TEST(EnosysTest, RequestThatIsNotKnownIsRefused) {
  EXPECT_THAT(RowsOf(R"(
static int fuse_access(struct inode *inode, u32 opcode) {
  struct fuse_args args = {};
  args.opcode = opcode;
  return fuse_simple_request(&args);
}
int first(struct inode *inode) {
  int err = fuse_access(inode, ask());
  if (err == -ENOSYS) inode->fc->no_access = 1;
  return err;
}
)"),
              Contains(HasSubstr("it sets `fuse_conn.no_access=1` for a "
                                 "request that is not known")));
}

}  // namespace
}  // namespace dcfs

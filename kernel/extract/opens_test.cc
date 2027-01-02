// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which open files the kernel releases (opens.h), of a small file.c with the
// shapes of the kernels' own, and of one change of it at a time.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
#include "kernel/extract/opens.h"

#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/opcodes.h"

namespace dcfs {
namespace {

using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

constexpr std::string_view kTypes = R"(
typedef unsigned int u32;
typedef unsigned long u64;
typedef unsigned long size_t;
int ask(void);
void look(void *p);
void *memset(void *p, int c, size_t n);
_Bool IS_ERR(const void *p);
int PTR_ERR_OR_ZERO(const void *p);
long PTR_ERR(const void *p);
void *ERR_PTR(long error);
void *kzalloc_noprof(size_t n);
void kfree(void *p);
typedef struct { int refs; } refcount_t;
void refcount_set(refcount_t *r, int n);
_Bool refcount_dec_and_test(refcount_t *r);
#define FMODE_OPENED (1 << 19)
enum fuse_opcode {
  FUSE_OPEN = 14, FUSE_RELEASE = 18, FUSE_OPENDIR = 27, FUSE_RELEASEDIR = 29,
  FUSE_CREATE = 35
};
struct file { u32 f_mode; void *private_data; };
struct inode { int number; };
int finish_open(struct file *file, void *entry, int (*open)(struct file *));
struct fuse_open_out { u64 fh; u32 open_flags; int backing_id; };
struct fuse_attr { u32 mode; };
struct fuse_entry_out { u64 nodeid; struct fuse_attr attr; };
struct fuse_release_in { u64 fh; u32 flags; };
struct fuse_in_arg { unsigned size; const void *value; };
struct fuse_arg { unsigned size; void *value; };
struct fuse_args {
  u64 nodeid; u32 opcode; _Bool out_argvar:1;
  struct fuse_in_arg in_args[4]; struct fuse_arg out_args[2];
};
struct fuse_release_args {
  struct fuse_args args; struct fuse_release_in inarg; struct inode *inode;
};
union fuse_file_args {
  struct fuse_open_out open_outarg; struct fuse_release_args release_args;
};
struct fuse_conn { unsigned no_open:1; unsigned no_opendir:1; };
struct fuse_file {
  struct fuse_conn *fm; union fuse_file_args *args; u64 kh; u64 fh; u64 nodeid;
  refcount_t count; _Bool flock:1;
};
struct file_operations {
  int (*open)(struct inode *inode, struct file *file);
  int (*release)(struct inode *inode, struct file *file);
};
long fuse_simple_request(struct fuse_args *args);
int fuse_simple_background(struct fuse_args *args);
)";

constexpr std::string_view kCommon = R"(
static struct fuse_file *fuse_file_alloc(struct fuse_conn *fc, _Bool release) {
  struct fuse_file *ff = kzalloc_noprof(sizeof(*ff));
  if (!ff) return 0;
  ff->fm = fc;
  if (release) {
    ff->args = kzalloc_noprof(sizeof(*ff->args));
    if (!ff->args) { kfree(ff); return 0; }
  }
  refcount_set(&ff->count, 1);
  return ff;
}
static void fuse_file_free(struct fuse_file *ff) { kfree(ff->args); kfree(ff); }
static void fuse_file_put(struct fuse_file *ff, _Bool sync) {
  if (refcount_dec_and_test(&ff->count)) {
    struct fuse_release_args *ra = &ff->args->release_args;
    struct fuse_args *args = ra ? &ra->args : 0;
    if (!args) {
    } else if (args->opcode == 18 && ff->fm->no_open) {
      look(ra);
    } else if (sync) {
      fuse_simple_request(args);
    } else {
      fuse_simple_background(args);
    }
    kfree(ff);
  }
}
static void fuse_prepare_release(struct fuse_file *ff, int opcode) {
  struct fuse_release_args *ra = &ff->args->release_args;
  look(&ff->nodeid);
  if (!ra) return;
  memset(ff->args, 0, sizeof(*ff->args));
  ra->inarg.fh = ff->fh;
  ra->args.in_args[0].value = &ra->inarg;
  ra->args.opcode = opcode;
  ra->inode = (struct inode *)(long)ask();
}
static void fuse_sync_release(struct fuse_file *ff) {
  fuse_prepare_release(ff, 18);
  fuse_file_put(ff, 1);
}
static void fuse_file_release(struct fuse_file *ff, _Bool isdir) {
  fuse_prepare_release(ff, isdir ? 29 : 18);
  if (ff->flock) look(ff);
  fuse_file_put(ff, 0);
}
static int fuse_send_open(u64 nodeid, int opcode, struct fuse_open_out *out) {
  struct fuse_args args = {};
  args.opcode = opcode;
  args.nodeid = nodeid;
  args.out_args[0].value = out;
  return fuse_simple_request(&args);
}
static struct fuse_file *fuse_file_open(struct fuse_conn *fc, u64 nodeid,
                                        _Bool isdir) {
  int opcode = isdir ? 27 : 14;
  _Bool open = isdir ? !fc->no_opendir : !fc->no_open;
  _Bool release = !isdir || open;
  struct fuse_file *ff = fuse_file_alloc(fc, release);
  if (!ff) return ERR_PTR(-12);
  ff->fh = 0;
  if (open) {
    struct fuse_open_out *outargp = &ff->args->open_outarg;
    int err = fuse_send_open(nodeid, opcode, outargp);
    if (!err) {
      ff->fh = outargp->fh;
    } else if (err != -38) {
      fuse_file_free(ff);
      return ERR_PTR(err);
    } else if (isdir) {
      kfree(ff->args);
      ff->args = 0;
      fc->no_opendir = 1;
    } else {
      fc->no_open = 1;
    }
  }
  ff->nodeid = nodeid;
  return ff;
}
static int fuse_do_open(struct fuse_conn *fc, struct file *file, _Bool isdir) {
  struct fuse_file *ff = fuse_file_open(fc, 5, isdir);
  if (!IS_ERR(ff)) file->private_data = ff;
  return PTR_ERR_OR_ZERO(ff);
}
static int fuse_finish_open(struct file *file) { return ask(); }
)";

// As fuse_open, fuse_dir_open and their `release`.
constexpr std::string_view kOpen = R"(
static int fuse_open(struct inode *inode, struct file *file) {
  struct fuse_conn *fc = (struct fuse_conn *)inode;
  int err = fuse_do_open(fc, file, 0);
  if (!err) {
    struct fuse_file *ff = file->private_data;
    err = fuse_finish_open(file);
    if (err) fuse_sync_release(ff);
  }
  return err;
}
static int fuse_dir_open(struct inode *inode, struct file *file) {
  return fuse_do_open((struct fuse_conn *)inode, file, 1);
}
static int fuse_release(struct inode *inode, struct file *file) {
  look(inode);
  fuse_file_release(file->private_data, 0);
  return 0;
}
static int fuse_dir_release(struct inode *inode, struct file *file) {
  fuse_file_release(file->private_data, 1);
  return 0;
}
static const struct file_operations fuse_file_operations = {
  .open = fuse_open, .release = fuse_release,
};
static const struct file_operations fuse_dir_operations = {
  .open = fuse_dir_open, .release = fuse_dir_release,
};
)";

// As fuse_create_open.
constexpr std::string_view kCreate = R"(
int fuse_create_open(struct fuse_conn *fc, struct file *file) {
  struct fuse_args args = {};
  struct fuse_entry_out outentry;
  struct fuse_open_out *outopenp;
  struct fuse_file *ff = fuse_file_alloc(fc, 1);
  int err = -12;
  if (!ff) return err;
  outopenp = &ff->args->open_outarg;
  args.opcode = 35;
  args.out_argvar = 1;
  args.out_args[0].value = &outentry;
  args.out_args[1].value = outopenp;
  err = fuse_simple_request(&args);
  if (err < 0) goto out;
  err = -5;
  if (!outentry.nodeid || outentry.attr.mode > 7) goto out;
  ff->fh = outopenp->fh;
  if (ask()) {
    fuse_sync_release(ff);
    return -12;
  }
  err = ask();
  if (!err) {
    file->private_data = ff;
    err = finish_open(file, 0, fuse_finish_open);
  }
  if (err) {
    if (!(file->f_mode & FMODE_OPENED)) fuse_sync_release(ff);
  }
  return err;
out:
  fuse_file_free(ff);
  return err;
}
)";

// As fuse_fileattr_get.
constexpr std::string_view kNoFile = R"(
int fuse_fileattr_get(struct fuse_conn *fc) {
  int err;
  _Bool isdir = ask();
  struct fuse_file *ff = fuse_file_open(fc, 5, isdir);
  if (IS_ERR(ff)) return PTR_ERR(ff);
  err = ask();
  look(ff);
  fuse_file_release(ff, isdir);
  return err;
}
)";

std::vector<std::string> RowsOfText(std::string_view text) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(text, {"-std=gnu11"}, "fs/fuse/file.c");
  if (!unit.ok()) {
    return {unit.status().ToString()};
  }
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  std::vector<std::string> requests = {
      "k fs/fuse/file.c:fuse_send_open#1 derived | via=fuse_simple_request | "
      "op=14[FUSE_OPEN] | in=-",
      "k fs/fuse/file.c:fuse_file_put#1 derived | via=fuse_simple_background | "
      "op=18[FUSE_RELEASE] | in=-"};
  absl::StatusOr<std::vector<Opcode>> opcodes = DeclaredOpcodes("k", contexts);
  if (!opcodes.ok()) {
    return {opcodes.status().ToString()};
  }
  return OpenRows("k", contexts, "", requests, *opcodes);
}

std::string TextOf(std::string_view code) {
  return absl::StrCat(kTypes, "# 1 \"fs/fuse/file.c\"\n", code);
}

std::vector<std::string> RowsOf(std::string_view code) {
  return RowsOfText(TextOf(absl::StrCat(kCommon, code)));
}

// The rows of `code` with `to` for `from`, or what is wrong with that.
std::vector<std::string> RowsWith(std::string_view code, std::string_view from,
                                  std::string_view to) {
  std::string text = TextOf(absl::StrCat(kCommon, code));
  std::string changed = absl::StrReplaceAll(text, {{from, to}});
  return changed == text
             ? std::vector{absl::StrCat("nothing is changed: ", from)}
             : RowsOfText(changed);
}

constexpr std::string_view kLast =
    "k release fs/fuse/file.c:fuse_file_put | the last `fuse_file.count` | "
    "after asking `!args`, `args->opcode == 18`, `ff->fm->no_open`, "
    "`refcount_dec_and_test(&ff->count)`, `sync`";

TEST(OpensTest, AFileThatIsOpenIsReleased) {
  EXPECT_THAT(
      RowsOf(kOpen),
      ElementsAre(
          "k open fs/fuse/file.c:fuse_dir_open | one | by=file | "
          "for=fuse_dir_operations.open",
          "k open fs/fuse/file.c:fuse_open | one | by=FUSE_RELEASE,file | "
          "for=fuse_file_operations.open",
          "k release fs/fuse/file.c:fuse_dir_release | one | "
          "by=FUSE_RELEASEDIR | for=fuse_dir_operations.release",
          kLast,
          "k release fs/fuse/file.c:fuse_release | one | by=FUSE_RELEASE | "
          "for=fuse_file_operations.release"));
}

TEST(OpensTest, AReplyThatIsRefusedIsNot) {
  EXPECT_THAT(RowsOf(kCreate),
              Contains(HasSubstr("fuse_create_open | one; none if "
                                 "`outentry.attr.mode > 7`; none if not "
                                 "`outentry.nodeid` | by=FUSE_RELEASE,file")));
}

TEST(OpensTest, OneThatNoFileHasIsReleased) {
  EXPECT_THAT(RowsOf(kNoFile),
              Contains(HasSubstr("fuse_fileattr_get | one | "
                                 "by=FUSE_RELEASE,FUSE_RELEASEDIR | ")));
}

// What the kernel writes another way is the same.
TEST(OpensTest, AnotherWayToWriteItIsTheSame) {
  for (const auto &[code, from, to] :
       std::vector<std::tuple<std::string_view, std::string, std::string>>{
           {kOpen, "return ask(); }", "look(file); return ask() || 0; }"},
           {kOpen, "look(&ff->nodeid);",
            "if (ask() || (ask() && ask())) look(0);"
            "_Bool some = ask() || (ask() && ask()); if (some) look(0);"},
           {kOpen, "look(&ff->nodeid);",
            "static struct fuse_args more; fuse_simple_background(&more);"},
           {kCreate, "if (!(file->f_mode & FMODE_OPENED)) ", ""},
           {kCreate, "err = -5;",
            "err = -5; if (PTR_ERR_OR_ZERO((void *)(long)ask())) look(0);"},
           {kNoFile, "_Bool release = !isdir || open;",
            "_Bool release = !(isdir && !open);"}}) {
    EXPECT_EQ(RowsWith(code, from, to), RowsOf(code)) << to;
  }
}

// What is not followed is no row that says something.
TEST(OpensTest, WhatIsNotKnownIsRefused) {
  for (const auto &[code, from, to, why] : std::vector<
           std::tuple<std::string_view, std::string, std::string, std::string>>{
           {kOpen, "if (err) fuse_sync_release(ff);", "",
            "it returns what may be an error, with an open file in the file"},
           {kOpen, "if (err) fuse_sync_release(ff);", "if (err) look(ff);",
            "it releases an open file nowhere, and has asked nothing of the "
            "reply that says so"},
           {kOpen, "if (err) fuse_sync_release(ff);",
            "if (!err) fuse_sync_release(ff);",
            "it is done twice with one open file"},
           {kOpen, "ff->fh = outargp->fh;", "",
            "it drops an open file, and made no RELEASE of its handle"},
           {kOpen, "ra->inarg.fh = ff->fh;", "ra->inarg.fh = ff->kh;",
            "it drops an open file, and made no RELEASE of its handle"},
           {kOpen, "in_args", "inputs",
            "it drops an open file, and made no RELEASE of its handle"},
           {kOpen, "ra->args.opcode = opcode;", "ra->args.opcode = 14;",
            "it drops an open file, and made no RELEASE of its handle"},
           {kOpen, "fuse_file_put(ff, 1);",
            "fuse_file_put((struct fuse_file *)(long)ask(), 1);",
            "it drops an open file that is not known"},
           {kOpen, "args.out_args[0].value = out;",
            "args.out_args[0].value = out; static struct fuse_args more;"
            "fuse_simple_request(&more);",
            "it sends what is not known"},
           {kOpen, "  look(&ff->nodeid);",
            "((struct fuse_file *)(long)ask())->args = 0;",
            "it drops an open file, and made no RELEASE of its handle"},
           {kOpen, "  fuse_prepare_release(ff, 18);",
            "ff->args = 0; fuse_prepare_release(ff, 18);",
            "what it sends for an open file is not known"},
           {kOpen, "fuse_file_release(file->private_data, 0);",
            "((struct file *)(long)ask())->private_data = 0;"
            "fuse_file_release(file->private_data, 0);",
            "it drops an open file that is not known"},
           {kOpen, "static int fuse_finish_open(",
            "static void drop(struct fuse_file *ff) {"
            "  refcount_dec_and_test(&ff->count); }"
            "static int fuse_finish_open(",
            "it drops one, and sends nothing"},
           {kCreate, "    fuse_sync_release(ff);\n    return -12;",
            "    return -12;",
            "it releases an open file nowhere, and has asked nothing of the "
            "reply that says so"},
           {kCreate, "if (!(file->f_mode & FMODE_OPENED)) ", "if (ask()) ",
            "it releases an open file nowhere"},
           {kNoFile, "fuse_file_release(ff, isdir);", "", "it releases none"},
       }) {
    EXPECT_THAT(RowsWith(code, from, to),
                Contains(AllOf(HasSubstr(" not derived: which open files it "
                                         "releases: "),
                               HasSubstr(why))))
        << to;
  }
}

TEST(OpensTest, AFileWithNoOpenFileIsRefused) {
  EXPECT_THAT(
      RowsOfText(TextOf("int fuse_release(struct file *file) {"
                        "  struct fuse_release_in in; in.fh = 1; return 0; }")),
      ElementsAre(HasSubstr("no `fh` is where a file has it")));
}

// The file that the VFS releases is the one that it gave to be opened.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(OpensTest, AnotherFileThanTheOneThatIsOpenedIsRefused) {
  for (const auto &[code, from, to, why] : std::vector<
           std::tuple<std::string_view, std::string, std::string, std::string>>{
           {kOpen, "fuse_dir_open(struct inode *inode, struct file *file) {",
            "fuse_dir_open(struct inode *inode, struct file *other,"
            " struct file *file) {",
            "it is given two files, and nothing says which of them is opened"},
           {kOpen, "fuse_dir_release(struct inode *inode, struct file *file) {",
            "fuse_dir_release(struct file *other, struct file *file) {",
            "it is given two files, and nothing says which of them is opened"},
           {kOpen, "return fuse_do_open((struct fuse_conn *)inode, file, 1);",
            "return fuse_do_open((struct fuse_conn *)inode,"
            " (struct file *)(long)ask(), 1);",
            "it puts an open file in another file than the one it opens"},
           {kOpen, "return fuse_do_open((struct fuse_conn *)inode, file, 1);",
            "return fuse_do_open((struct fuse_conn *)inode, file + 1, 1);",
            "it puts an open file in another file than the one it opens"},
           {kCreate, "finish_open(file,", "finish_open((struct file *)0,",
            "it opens another file than the one that it is given"}}) {
    EXPECT_THAT(RowsWith(code, from, to),
                Contains(AllOf(HasSubstr(" not derived: which open files it "
                                         "releases: "),
                               HasSubstr(why))))
        << to;
  }
}

// One that nothing asks for is no row.
TEST(OpensTest, NoOpenIsNoRow) {
  EXPECT_THAT(RowsOfText(TextOf("")), IsEmpty());
}

}  // namespace
}  // namespace dcfs

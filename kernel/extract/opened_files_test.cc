// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether the VFS releases the files that finish_open opened and no other
// (opened_files.h), on small functions with the shapes of fs/open.c's and
// fs/file_table.c's, and on one change of them at a time.
// No proof: what Clang makes of C has no model to prove against. None tried.
#include "kernel/extract/opened_files.h"

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/program.h"

namespace dcfs {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

constexpr int kOpened = 1 << 19;

constexpr std::string_view kTypes = R"(
#define FMODE_READ (1u << 0)
#define FMODE_WRITE (1u << 1)
#define FMODE_CAN_ODIRECT (1u << 15)
#define FMODE_OPENED (1u << 19)
struct file;
struct inode { int mode; };
struct address_space_operations { int (*direct_IO)(struct file *); };
struct address_space { const struct address_space_operations *a_ops; };
struct file_operations {
  int (*open)(struct inode *, struct file *);
  int (*release)(struct inode *, struct file *);
};
struct file {
  unsigned f_mode;
  unsigned f_flags;
  struct inode *f_inode;
  struct address_space *f_mapping;
  const struct file_operations *f_op;
};
int finish_open(struct file *file, int (*open)(struct inode *, struct file *));
extern struct file spare;
int ask(void);
void path_get(struct file *file);
void path_let(struct file **held);
)";

constexpr std::string_view kVfs = R"(
static int is_path(struct file *f) { return ask(); }
static int do_dentry_open(struct file *f,
                          int (*open)(struct inode *, struct file *)) {
  struct inode *inode = f->f_inode;
  int error;
  int seen[2];
  seen[ask()] = is_path(f);
  f->f_flags &= ~1u;
  if (__builtin_expect(f->f_flags & 64, 0)) {
    f->f_mode = 16384 | FMODE_OPENED;
    return 0;
  }
  if ((f->f_mode & (FMODE_READ | FMODE_WRITE)) == FMODE_READ) {
    path_get(f);
  } else if (f->f_mode & FMODE_WRITE) {
    error = ask();
    if (error) goto cleanup_file;
    f->f_mode |= 8;
  }
  if (!open) open = f->f_op->open;
  if (open) {
    error = open(inode, f);
    if (error) goto cleanup_all;
  }
  f->f_mode |= FMODE_OPENED;
  if (f->f_mode & 4) f->f_mode &= ~4u;
  if (f->f_mapping->a_ops && f->f_mapping->a_ops->direct_IO)
    f->f_mode |= FMODE_CAN_ODIRECT;
  if ((f->f_flags & 16384) && !(f->f_mode & FMODE_CAN_ODIRECT)) return -22;
  return 0;
cleanup_all:
  if (error > 0) error = -22;
cleanup_file:
  f->f_inode = 0;
  return error;
}
int finish_open(struct file *file, int (*open)(struct inode *, struct file *)) {
  if (__builtin_expect(!!(file->f_mode & FMODE_OPENED), 0)) {
    asm volatile("ud2");
    __builtin_unreachable();
  }
  path_get(file);
  return do_dentry_open(file, open);
}
void __fput(struct file *file) {
  struct file *held __attribute__((cleanup(path_let))) = file;
  unsigned mode = file->f_mode;
  if (__builtin_expect(!(file->f_mode & FMODE_OPENED), 0)) goto out;
  path_get(file);
  if (file->f_op->release) file->f_op->release(file->f_inode, file);
  if (mode & 16384) ask();
out:
  path_get(file);
}
)";

constexpr std::string_view kFuse = R"(
int fuse_create_open(struct file *file) {
  if ((file->f_mode) & FMODE_WRITE) ask();
  file->f_mode |= 1048576;
  file->f_mode &= ~4u;
  return finish_open(file, 0);
}
)";

// What is read of a dir.c of `fuse` and a file of the VFS of `vfs`.
OpenedFiles Read(std::string_view vfs, std::string_view fuse = kFuse,
                 std::string_view target = "x86_64-linux-gnu") {
  std::vector<std::unique_ptr<clang::ASTUnit>> units;
  std::vector<clang::ASTContext *> contexts;
  for (const auto &[text, name] :
       {std::pair(fuse, std::string("/src/fs/fuse/dir.c")),
        std::pair(vfs, std::string("/src/fs/open.c"))}) {
    absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
        ParseUnit(absl::StrCat(kTypes, text),
                  {"-std=gnu11", absl::StrCat("--target=", target)}, name);
    if (!unit.ok()) {
      return {.refused = {unit.status().ToString()}};
    }
    contexts.push_back(&(*unit)->getASTContext());
    units.push_back(*std::move(unit));
  }
  std::span<clang::ASTContext *const> all = contexts;
  return ReadOpenedFiles(FuseProgram(all.first(1), "/src"), all.subspan(1));
}

// `text` with its one `from` made `to`.
std::string With(std::string_view text, std::string_view from,
                 std::string_view to) {
  std::string changed(text);
  EXPECT_EQ(absl::StrReplaceAll({{from, to}}, &changed), 1) << from;
  return changed;
}

TEST(OpenedFiles, TheVfsReleasesWhatFinishOpenOpened) {
  OpenedFiles files = Read(kVfs);
  EXPECT_EQ(files.bit, kOpened);
  EXPECT_THAT(files.refused, IsEmpty());
  // What is at a number is no file's that is followed.
  EXPECT_THAT(
      Read(With(kVfs, "  if (mode & 16384) ask();\n",
                "  if (((struct file *)64)->f_flags) *(int *)64 = 1;\n"))
          .refused,
      IsEmpty());
  // Another file's bit says nothing of this one's.
  EXPECT_THAT(
      Read(With(kVfs, "  if (f->f_mode & 4) f->f_mode &= ~4u;\n",
                "  if (spare.f_mode & FMODE_OPENED) return ask();\n"))
          .refused,
      ElementsAre("finish_open: it may return 0 for a file without the bit, or "
                  "fail for one"));
  // Who calls no finish_open needs no VFS.
  EXPECT_THAT(Read("", "int ask_more(void) { return ask(); }").refused,
              IsEmpty());
}

// arch/mips/include/asm/bug.h: no path ends at its BUG_ON.
TEST(OpenedFiles, ABugMayBeATrap) {
  std::string traps =
      With(With(kVfs,
                R"(  if (__builtin_expect(!!(file->f_mode & FMODE_OPENED), 0)) {
    asm volatile("ud2");
    __builtin_unreachable();
  }
)",
                "  __BUG_ON(file->f_mode & FMODE_OPENED);\n"),
           "int finish_open(",
           R"(static inline void __BUG_ON(unsigned long condition) {
  if (__builtin_constant_p(condition)) {
    if (condition) __builtin_unreachable();
    else return;
  }
  asm volatile("tne $0, %0, %1" : : "r"(condition), "i"(512));
}
int finish_open()");
  constexpr std::string_view kMips = "mips-linux-gnu";
  EXPECT_THAT(Read(traps, kFuse, kMips).refused, IsEmpty());
  EXPECT_THAT(
      Read(With(traps, "tne $0, %0, %1", "teq $0, %0, %1"), kFuse, kMips)
          .refused,
      ElementsAre("finish_open: it may return 0 for a file without the bit, or "
                  "fail for one"));
}

TEST(OpenedFiles, IsRefusedWhereItIsNotSo) {
  constexpr std::string_view kOther =
      "finish_open: it may return 0 for a file without the bit, or fail for "
      "one";
  constexpr std::string_view kUses =
      "finish_open: it uses the mode of a file in a way that is not followed";
  constexpr std::string_view kReleases =
      "  if (file->f_op->release) file->f_op->release(file->f_inode, file);\n";
  constexpr std::string_view kGives =
      "__fput: it gives release to what is not followed";
  constexpr std::string_view kMode =
      "finish_open: it changes the mode of a file in a way that is not "
      "followed";
  for (
      const auto &[from, to, why] : std::vector<
          std::tuple<std::string_view, std::string_view, std::string_view>>{
          {"  f->f_mode |= FMODE_OPENED;\n", "", kOther},
          {"16384 | FMODE_OPENED", "16384", kOther},
          {"  f->f_mode |= FMODE_OPENED;\n",
           "  f->f_mode |= FMODE_OPENED;\n  if (ask()) return -5;\n", kOther},
          {"    if (error) goto cleanup_all;\n",
           "    if (error) { error = 0; goto cleanup_file; }\n", kOther},
          {"    if (error) goto cleanup_all;\n",
           "    f->f_mode |= FMODE_OPENED;\n    if (error) goto cleanup_all;\n",
           kOther},
          {"  if (f->f_mode & 4) f->f_mode &= ~4u;\n", "  f->f_mode &= 4;\n",
           kOther},
          {"  if (f->f_mode & 4) f->f_mode &= ~4u;\n",
           "  f->f_mode |= ask();\n", kMode},
          {"  if (f->f_mode & 4) f->f_mode &= ~4u;\n", "  f->f_mode ^= 4;\n",
           kMode},
          {"  if (f->f_mode & 4) f->f_mode &= ~4u;\n", "  spare.f_mode |= 4;\n",
           kMode},
          {"  if (f->f_mode & 4) f->f_mode &= ~4u;\n", "  f->f_mode = ask();\n",
           "finish_open: it gives a file a mode that is not followed"},
          {"__builtin_expect(!!(file->f_mode & FMODE_OPENED), 0)", "ask()",
           "finish_open asks for no one bit of f_mode"},
          {"!!(file->f_mode & FMODE_OPENED)",
           "!!(file->f_mode & (FMODE_OPENED | FMODE_READ))",
           "finish_open asks for no one bit of f_mode"},
          {"__builtin_expect(!(file->f_mode & FMODE_OPENED), 0)", "ask()",
           "__fput: it may call release for a file without the bit"},
          {kReleases, "",
           "__fput: it may call no release for a file with the bit"},
          {kReleases,
           "  if (ask()) return;\n  file->f_op->release(file->f_inode, "
           "file);\n",
           "__fput: it may call no release for a file with the bit"},
          {kReleases,
           "  if (file->f_op->release && ask())\n"
           "    file->f_op->release(file->f_inode, file);\n",
           "__fput: it may call no release for a file with the bit"},
          {kReleases,
           "  file->f_op->release(file->f_inode, file);\n"
           "  if (ask()) file->f_op->release(file->f_inode, file);\n",
           "__fput: it may call release twice"},
          {"    error = open(inode, f);\n",
           "    error = open(inode, f);\n    if (!error) open(inode, f);\n",
           "finish_open: it may call open twice"},
          {"    error = open(inode, f);\n",
           "    error = open(inode, f);\n    if (error) open(inode, f);\n",
           "finish_open: it may call open twice"},
          {"  if (!open) open = f->f_op->open;\n", "",
           "do_dentry_open: it calls no open"},
          {"  if (!open) open = f->f_op->open;\n",
           "  if (!open) {\n    f->f_mode |= FMODE_OPENED;\n"
           "    return f->f_op->open(inode, f);\n  }\n",
           "do_dentry_open: the file may have the bit where open failed, or "
           "lack it"},
          {"  if (!open) open = f->f_op->open;\n",
           "  if (!open) return f->f_op->open(inode, f);\n",
           "do_dentry_open: the file may have the bit where open failed, or "
           "lack it"},
          {kReleases,
           "  int (*by)(struct inode *, struct file *) = file->f_op->release;\n"
           "  if (by) by(file->f_inode, file);\n",
           kGives},
          {kReleases,
           "  int (*by)(struct inode *, struct file *) = file->f_op->release;\n"
           "  extern void later(void *); later(&by);\n",
           kGives},
          {kReleases,
           "  struct { int (*by)(struct inode *, struct file *); } kept;\n"
           "  kept.by = file->f_op->release;\n"
           "  extern void later(void *); later(&kept);\n",
           kGives},
          {kReleases,
           "  struct file_operations kept = *file->f_op;\n"
           "  extern void later(void *); later(&kept);\n",
           kGives},
          {kReleases,
           "  extern void later(const void *); later(&file->f_op->release);\n",
           kGives},
          {kReleases, "  (*file->f_op->release)(file->f_inode, file);\n",
           kGives},
          {kReleases,
           "  if (file->f_op->release != 0)\n"
           "    file->f_op->release(file->f_inode, file);\n",
           kGives},
          {"  unsigned mode = file->f_mode;\n",
           "  unsigned mode = file->f_mode;\n"
           "  int (*by)(struct file *) = (int (*)(struct file *))(long)ask();\n"
           "  by(file);\n",
           "__fput: it calls a pointer that it does not load from a field "
           "there"},
          {kReleases, "  int (*by)(struct file *) = 0;\n  by(file);\n",
           "__fput: it calls a pointer that it does not load from a field "
           "there"},
          {kReleases,
           "  extern void later(void *); later(file->f_op->release);\n",
           kGives},
          {kReleases, "  extern void *later; later = file->f_op->release;\n",
           kGives},
          {kReleases,
           "  extern void later(int (*)(struct inode *, struct file *));\n"
           "  later(file->f_op->release);\n",
           kGives},
          {"  unsigned mode = file->f_mode;\n",
           "  unsigned *at = &file->f_mode, mode = *at;\n",
           "__fput: it uses the mode of a file in a way that is not followed"},
          {"  if (f->f_mode & 4) f->f_mode &= ~4u;\n",
           "  unsigned *at = &f->f_mode; *at &= ~FMODE_OPENED;\n", kUses},
          {"  if (f->f_mode & 4) f->f_mode &= ~4u;\n", "  f->f_mode++;\n",
           kUses},
          {"  if (f->f_mode & 4) f->f_mode &= ~4u;\n", "  spare.f_mode = 4;\n",
           "finish_open: it gives a file a mode that is not followed"},
          {"  f->f_flags &= ~1u;\n",
           "  if (ask()) return do_dentry_open(f, open);\n",
           "finish_open: it calls do_dentry_open, which calls it, or of which "
           "Clang builds no CFG"},
          {"void __fput(struct file *file) {\n",
           "struct ref { struct file *file; };\n"
           "void __fput(struct ref *ref) {\n"
           "  struct file *file = ref->file;\n",
           "__fput: its first parameter has no f_mode"},
          {"int finish_open(",
           "int finish_open(struct file *file, int (*open)("
           "struct inode *, struct file *));\nint finish(",
           "finish_open, do_dentry_open or __fput is not read"},
          {"static int do_dentry_open(",
           "static int do_dentry_open(struct file *f, int (*open)("
           "struct inode *, struct file *));\nint do_open(",
           "finish_open, do_dentry_open or __fput is not read"},
          {"void __fput(", "void fput(",
           "finish_open, do_dentry_open or __fput is not read"},
      }) {
    EXPECT_THAT(Read(With(kVfs, from, to)).refused, ElementsAre(why))
        << from << " -> " << to;
  }
}

TEST(OpenedFiles, TheReleaseMayBeAskedForInOtherWays) {
  for (std::string_view asks :
       {"  if (!file->f_op->release) return;\n"
        "  file->f_op->release(file->f_inode, file);\n",
        "  static const struct file_operations none = {};\n"
        "  if (file->f_op->release)\n"
        "    (file->f_op->release)(file->f_inode, file);\n"}) {
    EXPECT_THAT(Read(With(kVfs,
                          "  if (file->f_op->release) "
                          "file->f_op->release(file->f_inode, file);\n",
                          asks))
                    .refused,
                IsEmpty())
        << asks;
  }
}

TEST(OpenedFiles, FuseDoesNotOpenOneItself) {
  for (std::string_view changes :
       {"file->f_mode |= FMODE_OPENED;", "file->f_mode &= ~FMODE_OPENED;",
        "file->f_mode = 0;", "file->f_mode |= ask();", "file->f_mode ^= 1;",
        "file->f_mode++;", "unsigned *at = &file->f_mode; *at = 0;"}) {
    EXPECT_THAT(
        Read(kVfs, absl::StrCat(kFuse, "void more(struct file *file) { ",
                                changes, " }"))
            .refused,
        ElementsAre(
            "fs/fuse/dir.c:more: it may change whether a file is opened"))
        << changes;
  }
}

}  // namespace
}  // namespace dcfs

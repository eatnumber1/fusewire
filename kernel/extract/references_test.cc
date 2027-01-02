// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether the references of an object are followed (references.h), on a small
// file.c with the shapes of the kernels' own, and on one change of it at a
// time that breaks what is to be shown.
// No proof: what Clang makes of C has no model to prove against. None tried.
#include "kernel/extract/references.h"

#include <array>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/log/log.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/kernel_functions.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

constexpr std::string_view kTypes = R"(
typedef unsigned long size_t;
typedef struct { int refs; } refcount_t;
_Bool refcount_dec_and_test(refcount_t *r);
void refcount_inc(refcount_t *r);
void refcount_set(refcount_t *r, int n);
int refcount_read(refcount_t *r);
void *kzalloc_noprof(size_t size, int flags);
void *kmalloc_noprof(size_t size, int flags);
void kfree(const void *p);
void *ERR_PTR(long e);
_Bool IS_ERR(const void *p);
int PTR_ERR_OR_ZERO(const void *p);
struct inode { struct queue *queue; struct fuse_file *files; };
struct file { int flags; unsigned f_mode; const struct file_operations *f_op; void *private_data; };
struct file_operations {
  int (*open)(struct inode *, struct file *);
  int (*release)(struct inode *, struct file *);
  int (*flush)(struct file *);
};
struct address_space_operations {
  int (*writepages)(struct file *);
  int (*direct_IO)(struct file *);
};
int finish_open(struct file *file), do_dentry_open(struct file *f);
struct fuse_args { int opcode; int nodeid; void (*end)(struct fuse_args *, int); void *in; };
struct fuse_release_args { struct fuse_args args; int flags; };
struct fuse_file { int id; int fh; struct fuse_release_args *args; refcount_t count; };
struct fuse_io_args { struct fuse_args args; struct fuse_file *ff; };
void send(struct fuse_args *args);
int fuse_simple_background(int gfp, struct fuse_args *args);
int ask(void), fuse_simple_request(struct fuse_args *args);
void schedule(void);
struct wpc; struct kiocb { struct file *ki_filp; };
struct wpc_ops { int (*range)(struct wpc *); int (*submit)(struct wpc *, int); };
struct wpc { const struct wpc_ops *ops; struct inode *inode; void *priv; };
int iomap_writepages(struct wpc *wpc);
)";

// What the kernels' own have: an object is made, opened, released and got for
// each request that needs it, one of which is made in a round of write-back
// that another unit goes through.
constexpr std::string_view kFile = R"(
struct fuse_file *fuse_file_alloc(void) {
  struct fuse_file *ff = kzalloc_noprof(sizeof(*ff), 0);
  if (__builtin_expect(!ff, 0)) return ((void *)0);
  ff->args = kzalloc_noprof(sizeof(*ff->args), 0);
  if (!ff->args) { kfree(ff); return ((void *)0); }
  refcount_set(&ff->count, 1);
  return ff;
}
void fuse_file_free(struct fuse_file *ff) {
  kfree(ff->args);
  kfree(ff);
}
struct fuse_file *fuse_file_get(struct fuse_file *ff) {
  refcount_inc(&ff->count);
  return ff;
}
static void fuse_file_put(struct fuse_file *ff) {
  if (refcount_dec_and_test(&ff->count)) {
    struct fuse_args *args = ff->args ? &ff->args->args : ((void *)0);
    if (args) send(args);
    kfree(ff);
  }
}
struct fuse_file *fuse_file_open(void) {
  struct fuse_file *ff = fuse_file_alloc();
  if (!ff) return ERR_PTR(-12);
  int err = ask();
  if (err) { fuse_file_free(ff); return ERR_PTR(err); }
  return ff;
}
int fuse_do_open(struct file *file) {
  struct fuse_file *ff = fuse_file_open();
  if (!IS_ERR(ff)) file->private_data = ff;
  return PTR_ERR_OR_ZERO(ff);
}
static void fuse_prepare_release(struct fuse_file *ff, int opcode) {
  struct fuse_release_args *ra = ff->args;
  if (!ra) return;
  ra->args.nodeid = 1;
  ra->args.opcode = opcode;
}
static void fuse_file_release(struct fuse_file *ff) {
  fuse_prepare_release(ff, 18);
  fuse_file_put(ff);
}
static int fuse_open(struct inode *inode, struct file *file) {
  int err = fuse_do_open(file);
  if (err) return err;
  struct fuse_file *ff = file->private_data;
  err = ask();
  if (err) fuse_file_release(ff);
  return err;
}
static int fuse_release(struct inode *inode, struct file *file) {
  struct fuse_file *ff = file->private_data;
  fuse_file_release(ff);
  return 0;
}
int fuse_create_open(struct file *file) {
  struct fuse_file *ff = fuse_file_alloc();
  int err = -12;
  if (!ff) goto out;
  file->private_data = ff;
  err = finish_open(file);
  if (err) fuse_file_release(ff);
out:
  return err;
}
static void fuse_read_end(struct fuse_args *args, int err) {
  struct fuse_io_args *ia =
      (void *)((char *)args - __builtin_offsetof(struct fuse_io_args, args));
  if (ia->ff) fuse_file_put(ia->ff);
  kfree(ia);
}
void fuse_read(struct file *file) {
  struct fuse_file *ff = file->private_data;
  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);
  if (!ia) return;
  ia->ff = fuse_file_get(ff);
  ia->args.end = fuse_read_end;
  int err = fuse_simple_background(0, &ia->args);
  if (err) fuse_read_end(&ia->args, err);
}
static struct fuse_file *fuse_write_file_get(struct inode *inode) {
  struct fuse_file *ff = inode->files;
  if (ff) fuse_file_get(ff);
  return ff;
}
struct fill { struct fuse_io_args *ia; struct fuse_file *ff; };
static int fuse_range(struct wpc *wpc) {
  struct fill *data = wpc->priv;
  if (!data->ff) {
    data->ff = fuse_write_file_get(wpc->inode);
    if (!data->ff) return -5;
  }
  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);
  if (!ia) return -12;
  ia->ff = data->ff;
  fuse_file_get(ia->ff);
  ia->args.end = fuse_read_end;
  if (fuse_simple_background(0, &ia->args)) fuse_read_end(&ia->args, 0);
  return 0;
}
static int fuse_submit(struct wpc *wpc, int error) {
  struct fill *data = wpc->priv;
  if (data->ff) fuse_file_put(data->ff);
  return error;
}
static const struct wpc_ops fuse_wpc_ops = {
  .range = fuse_range,
  .submit = fuse_submit,
};
static int fuse_writepages(struct file *file) {
  struct fill data = {};
  struct wpc wpc = { .ops = &fuse_wpc_ops, .priv = &data };
  if (ask()) return -5;
  return iomap_writepages(&wpc);
}
static int fuse_direct_IO(struct file *file) { return 0; }
static const struct file_operations fuse_file_operations = {
  .open = fuse_open,
  .release = fuse_release,
};
static const struct address_space_operations fuse_file_aops = {
  .writepages = fuse_writepages,
  .direct_IO = fuse_direct_IO,
};
)";

// What fs/open.c and fs/file_table.c say of an opened file (opened_files.h).
constexpr std::string_view kVfs = R"(
int finish_open(struct file *file) {
  if (file->f_mode & 524288) __builtin_unreachable();
  int error = ask();
  if (error) return error;
  return do_dentry_open(file);
}
int do_dentry_open(struct file *f) {
  int error = f->f_op->open(0, f);
  if (error) return error;
  f->f_mode |= 524288;
  return 0;
}
void __fput(struct file *file) {
  if (file->f_mode & 524288) file->f_op->release(0, file);
}
)";

constexpr std::string_view kIomap = R"(
int iomap_writepages(struct wpc *wpc) {
  int error = 0;
  while (ask() && !error) error = wpc->ops->range(wpc);
  return wpc->ops->submit(wpc, error);
}
)";

const clang::FieldDecl *absl_nonnull CountOf(const clang::ASTContext &unit) {
  for (const clang::Decl *decl : unit.getTranslationUnitDecl()->decls()) {
    const auto *record = llvm::dyn_cast<clang::RecordDecl>(decl);
    if (record == nullptr || record->getName() != "fuse_file") {
      continue;
    }
    for (const clang::FieldDecl *field : record->fields()) {
      if (field->getName() == "count") {
        return field;
      }
    }
  }
  LOG(FATAL) << "no fuse_file.count";
}

// What is followed in a file.c of `file` and outer units of `iomap` and `vfs`.
References Follow(
    std::string_view file, std::string_view iomap = kIomap,
    std::string_view types = kTypes, int max_steps = kMaxSteps,
    std::string_view target = "x86_64-linux-gnu",
    std::optional<std::span<const KernelFunction>> known = std::nullopt,
    std::string_view vfs = kVfs) {
  std::vector<std::unique_ptr<clang::ASTUnit>> units;
  std::vector<clang::ASTContext *> contexts;
  for (const auto &[text, name] :
       {std::pair(file, std::string("/src/fs/fuse/file.c")),
        std::pair(iomap, std::string("/src/fs/iomap/buffered-io.c")),
        std::pair(vfs, std::string("/src/fs/open.c"))}) {
    absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
        ParseUnit(absl::StrCat(types, text),
                  {"-std=gnu11", absl::StrCat("--target=", target)}, name);
    if (!unit.ok()) {
      return {.refused = {unit.status().ToString()}};
    }
    contexts.push_back(&(*unit)->getASTContext());
    units.push_back(*std::move(unit));
  }
  std::span<clang::ASTContext *const> all = contexts;
  return FollowReferences(CountOf(*contexts[0]), all.first(1), all.subspan(1),
                          "/src", max_steps, known);
}

// `text` with its one `from` made `to`.
std::string With(std::string_view text, std::string_view from,
                 std::string_view to) {
  std::string changed(text);
  EXPECT_EQ(absl::StrReplaceAll({{from, to}}, &changed), 1) << from;
  return changed;
}

// Changes of kFile, one at a time: what, to what, and why that is refused.
using Changes = std::vector<
    std::tuple<std::string_view, std::string_view, std::string_view>>;

void ExpectRefused(const Changes &changes) {
  for (const auto &[from, to, why] : changes) {
    EXPECT_THAT(Follow(With(kFile, from, to)).refused, Contains(HasSubstr(why)))
        << from << " -> " << to;
  }
}

// Code after kFile, one at a time, and why it is refused.
using Additions = std::vector<std::pair<std::string, std::string_view>>;

void ExpectRefused(const Additions &additions) {
  for (const auto &[code, why] : additions) {
    EXPECT_THAT(Follow(absl::StrCat(kFile, code)).refused,
                Contains(HasSubstr(why)))
        << code;
  }
}

void ExpectShown(std::string_view code) {
  EXPECT_THAT(Follow(absl::StrCat(kFile, code)).refused, IsEmpty()) << code;
}

TEST(ReferencesTest, TheFileIsFilledBeforeItsCountEnds) {
  References shown = Follow(kFile);
  EXPECT_THAT(shown.refused, IsEmpty());
  EXPECT_THAT(shown.held_in, ElementsAre("fuse_io_args.ff"));
}

// No proof: the input is the kernel's C code. None tried.
TEST(ReferencesTest, APointerMayHave32Bits) {
  EXPECT_THAT(
      Follow(kFile, kIomap, kTypes, kMaxSteps, "mips-linux-gnu").refused,
      IsEmpty());
}

TEST(ReferencesTest, TheFirstReferenceIsDroppedOnceTheFileIsFilled) {
  constexpr std::string_view kUnfilled = "made no request of what is sent";
  ExpectRefused(Changes{
      {"  fuse_prepare_release(ff, 18);\n", "", kUnfilled},
      {"  fuse_prepare_release(ff, 18);\n  fuse_file_put(ff);",
       "  fuse_file_put(ff);\n  fuse_prepare_release(ff, 18);", kUnfilled},
      {"  ra->args.opcode = opcode;\n", "", kUnfilled},
      {"  ra->args.opcode = opcode;\n", "  if (ask()) ra->args.opcode = 1;\n",
       kUnfilled},
      {"  if (!ra) return;\n", "  if (ask()) return;\n", kUnfilled},
      // Filled, and then given to what may undo that.
      {"  ra->args.opcode = opcode;\n",
       "  ra->args.opcode = opcode;\n  send(&ra->args);\n", kUnfilled},
      // Filled, and then another is put in its place.
      {"  ra->args.opcode = opcode;\n",
       "  ra->args.opcode = opcode;\n  ff->args = kzalloc_noprof(8, 0);\n",
       kUnfilled},
  });
}

TEST(ReferencesTest, EachOtherReferenceIsDroppedByWhoTookIt) {
  constexpr std::string_view kNotTaken = "was not taken for it";
  ExpectRefused(Changes{
      {"  ia->ff = fuse_file_get(ff);\n", "  ia->ff = ff;\n",
       "in fuse_io_args.ff with no reference taken"},
      {"  fuse_file_get(ia->ff);\n", "  if (ask()) fuse_file_get(ia->ff);\n",
       kNotTaken},
      {"  ia->ff = fuse_file_get(ff);\n",
       "  ia->ff = ff;\n  schedule();\n  fuse_file_get(ff);\n",
       "in fuse_io_args.ff with no reference taken"},
      {"  if (ia->ff) fuse_file_put(ia->ff);\n",
       "  if (ia->ff) { fuse_file_put(ia->ff); fuse_file_put(ia->ff); }\n",
       kNotTaken},
      {"  if (data->ff) fuse_file_put(data->ff);\n",
       "  if (data->ff) { fuse_file_put(data->ff); fuse_file_put(data->ff); }",
       kNotTaken},
      {"  if (ff) fuse_file_get(ff);\n", "", "not taken for it"},
      {"  if (ff) fuse_file_get(ff);\n  return ff;",
       "  if (ff) fuse_file_get(ff);\n  while (ff) fuse_file_put(ff);\n"
       "  return ff;",
       kNotTaken},
      {"  kfree(ia);\n", "", "does not free the memory it is in"},
      {"  kfree(ia);\n", "  if (err) kfree(ia);\n",
       "does not free the memory it is in"},
      {"    kfree(ff);\n  }", "    kfree(ff);\n    fuse_file_put(ff);\n  }",
       "which calls it"},
  });
  ExpectRefused(Additions{
      {"void more(struct fuse_file *ff) { fuse_file_put(ff); }", kNotTaken},
      {"void more(struct file *file) { fuse_file_put(file->private_data); }",
       kNotTaken},
      {"_Bool more(struct fuse_file *ff) {"
       "  return refcount_dec_and_test(&ff->count);"
       "}",
       kNotTaken},
      // One more table, a pointer in memory, and a call by the table itself.
      {"static int more(struct file *file) {"
       "  fuse_file_put(file->private_data);"
       "  return 0;"
       "}"
       "static const struct file_operations ops = {.flush = more};",
       kNotTaken},
      {"static void more(struct fuse_args *args, int err) {"
       "  fuse_file_put(((struct fuse_io_args *)args)->ff);"
       "}"
       "void sets(struct fuse_args *args) { args->end = more; }",
       "does not free the memory it is in"},
      {"int more(struct inode *inode, struct file *file) {"
       "  return fuse_file_operations.release(inode, file);"
       "}",
       "without the reference that the object was made with"},
      {"int more(struct inode *inode, struct file *file) {"
       "  return fuse_release(inode, file);"
       "}",
       "without the reference that the object was made with"},
      {"static void again(struct fuse_file *ff, int n);"
       "static void more(struct fuse_file *ff) {"
       "  fuse_file_put(ff);"
       "  again(ff, 1);"
       "}"
       "static void again(struct fuse_file *ff, int n) { more(ff); }",
       kNotTaken},
  });
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, WhichFilesTheVfsReleasesIsRead) {
  EXPECT_THAT(Follow(kFile, kIomap, kTypes, kMaxSteps, "x86_64-linux-gnu",
                     std::nullopt, With(kVfs, "  f->f_mode |= 524288;\n", ""))
                  .refused,
              Contains(HasSubstr("finish_open: it may return 0")));
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, EachReferenceComesToItsEnd) {
  constexpr std::string_view kLeft = "may end with a reference that nobody has";
  constexpr std::string_view kFreed =
      "it frees fuse_io_args.ff, which may hold a reference";
  ExpectRefused(Changes{
      // The object that a failed open made, and one whose file is released.
      {"  if (err) { fuse_file_free(ff); return ERR_PTR(err); }\n",
       "  if (err) return ERR_PTR(err);\n", kLeft},
      {"  if (err) fuse_file_release(ff);\n  return err;\n", "  return err;\n",
       kLeft},
      {"  struct fuse_file *ff = file->private_data;\n  "
       "fuse_file_release(ff);\n",
       "  if (ask()) fuse_file_release(file->private_data);\n", kLeft},
      // What a write-back took for itself.
      {"  if (data->ff) fuse_file_put(data->ff);\n", "", kLeft},
      // The memory that holds one, where that is dropped at all.
      {"  if (ia->ff) fuse_file_put(ia->ff);\n", "", kLeft},
      {"  if (ia->ff) fuse_file_put(ia->ff);\n",
       "  if (err && ia->ff) fuse_file_put(ia->ff);\n", kFreed},
  });
  ExpectRefused(Additions{
      {"void more(struct fuse_file *ff) { fuse_file_get(ff); }", kLeft},
      {"void more(struct fuse_file *ff) {"
       "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
       "  if (ia) ia->ff = fuse_file_get(ff);"
       "}",
       kLeft},
      {"struct fuse_file *more(struct fuse_file *ff) {"
       "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
       "  if (ia) ia->ff = fuse_file_get(ff);"
       "  return ff;"
       "}",
       kLeft},
      // Memory that is in other memory of its own is with nobody yet.
      {"struct box { struct fuse_args *args; };"
       "void more(struct fuse_file *ff) {"
       "  struct box *box = kzalloc_noprof(sizeof(*box), 0);"
       "  if (!box) return;"
       "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
       "  if (!ia) return;"
       "  ia->ff = fuse_file_get(ff);"
       "  box->args = &ia->args;"
       "  schedule();"
       "}",
       kLeft},
      // Another function may have stored one.
      {"static void note(struct fuse_io_args *ia) {"
       "  if (ia->ff) refcount_read(&ia->ff->count);"
       "}"
       "void more(void) {"
       "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
       "  if (ia) note(ia);"
       "  kfree(ia);"
       "}",
       kFreed},
      {"void more(struct fuse_file *ff) {"
       "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
       "  if (!ia) return;"
       "  ia->ff = fuse_file_get(ff);"
       "  schedule();"
       "}",
       kLeft},
  });
  ExpectShown(
      "void more(struct fuse_file *ff) {"
      "  fuse_file_get(ff);"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (ia) schedule();"
      "  kfree(ia);"
      "  fuse_file_put(ff);"
      "}");
  ExpectShown(
      "void more(struct fuse_io_args *ia, struct fuse_file *ff) {"
      "  ia->ff = fuse_file_get(ff);"
      "  schedule();"
      "}");
  ExpectShown(
      "void more(struct fuse_file *ff, unsigned long at) {"
      "  fuse_file_get(ff);"
      "  kfree((void *)at);"
      "  fuse_file_put(ff);"
      "}");
}

// Nobody has the memory of a request that could not be sent but who sent it.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, WhatCouldNotBeSentIsTheSendersAgain) {
  constexpr std::string_view kLeft = "may end with a reference that nobody has";
  constexpr std::string_view kFreed =
      "it frees fuse_io_args.ff, which may hold a reference";
  constexpr std::string_view kEnds =
      "  if (err) fuse_read_end(&ia->args, err);\n";
  ExpectRefused(Changes{
      {kEnds, "  if (err) return;\n", kLeft},
      {kEnds, "  if (!err) fuse_read_end(&ia->args, err);\n", kLeft},
      {kEnds, "  if (err) kfree(ia);\n", kFreed},
      {"  if (fuse_simple_background(0, &ia->args)) fuse_read_end(&ia->args, "
       "0);\n",
       "  fuse_simple_background(0, &ia->args);\n", kLeft},
  });
  // The memory is one that the function was given, and it gets the reference
  // here or had one.
  constexpr std::string_view kSend =
      "void more(struct fuse_io_args *ia, struct fuse_file *ff) {"
      "  ia->ff = fuse_file_get(ff);"
      "  ia->args.end = fuse_read_end;"
      "  int err = fuse_simple_background(0, &ia->args);";
  constexpr std::string_view kHad =
      "void more(struct fuse_io_args *ia) {"
      "  int err = fuse_simple_background(0, &ia->args);"
      "  if (ask()) fuse_read_end(&ia->args, 0);";
  ExpectRefused(Additions{
      {absl::StrCat(kSend, "}"), kLeft},
      {absl::StrCat(kHad, "}"), kLeft},
      {absl::StrCat(kSend, "  if (err) fuse_simple_background(0, &ia->args);}"),
       kLeft},
  });
  ExpectShown(
      absl::StrCat(kSend, "  if (err) fuse_read_end(&ia->args, err);}"));
  ExpectShown(absl::StrCat(kSend,
                           "  if (err) err = fuse_simple_background(1, "
                           "&ia->args);"
                           "  if (err) fuse_read_end(&ia->args, err);}"));
  // Who calls it may see to that, and one that has no reference need not.
  ExpectShown(
      "static int try(struct fuse_io_args *ia) {"
      "  if (ia->ff) refcount_read(&ia->ff->count);"
      "  return fuse_simple_background(0, &ia->args);"
      "}"
      "void more(struct fuse_io_args *ia) {"
      "  int err = try(ia);"
      "  if (err) fuse_read_end(&ia->args, err);"
      "}");
  ExpectShown(
      "void more(struct fuse_file *ff) {"
      "  fuse_file_get(ff);"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (ia) fuse_simple_background(0, &ia->args);"
      "  fuse_file_put(ff);"
      "}");
}

// What ends a request has its memory, and so the reference in it.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, WhatEndsARequestDropsTheReferenceInIt) {
  constexpr std::string_view kLeft =
      "other_end: it may end with a reference that nobody has";
  constexpr std::string_view kUnsaid = "has not said what ends its request";
  constexpr std::string_view kMade =
      "void more(struct fuse_file *ff) {"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (!ia) return;"
      "  ia->ff = fuse_file_get(ff);";
  constexpr std::string_view kOther = "  ia->args.end = other_end;";
  constexpr std::string_view kSent =
      "  int err = fuse_simple_background(0, &ia->args);"
      "  if (err) fuse_read_end(&ia->args, err);"
      "}";
  constexpr std::string_view kNothing =
      "static void other_end(struct fuse_args *args, int err) { ask(); }";
  ExpectRefused(Changes{
      {"  ia->args.end = fuse_read_end;\n  int err", "  int err", kUnsaid}});
  ExpectRefused(Additions{
      {absl::StrCat(kNothing, kMade, kOther, kSent), kLeft},
      {absl::StrCat("static void other_end(struct fuse_args *args, int err) {"
                    "  if (!err) fuse_read_end(args, err);"
                    "}",
                    kMade, kOther, kSent),
       kLeft},
      {absl::StrCat("static void other_end(struct fuse_args *args, int err) {"
                    "  struct fuse_io_args *ia = (void *)((char *)args -"
                    "      __builtin_offsetof(struct fuse_io_args, args));"
                    "  kfree(ia);"
                    "}",
                    kMade, kOther, kSent),
       "other_end: it frees fuse_io_args.ff, which may hold a reference"},
      {absl::StrCat("int fuse_io_args(void);"
                    "static void other_end(struct fuse_args *args, int err) {"
                    "  kfree(args);"
                    "}",
                    kMade, kOther, kSent),
       "it frees memory that may hold a reference as a part of it"},
      // It is beside what has the reference, in a struct with both.
      {absl::StrCat("struct part { struct fuse_release_args ra; };"
                    "struct whole { struct part in; struct fuse_io_args ia; };"
                    "static void other_end(struct fuse_args *args, int err) {"
                    "  struct part *in = (void *)((char *)args -"
                    "      __builtin_offsetof(struct whole, ia.args));"
                    "  kfree(in);"
                    "}",
                    kMade, kOther, kSent),
       "it frees memory that may hold a reference as a part of it"},
      {absl::StrCat("static void other_end(struct fuse_args *args, int err) {"
                    "  void *whole = args;"
                    "  kfree(whole);"
                    "}",
                    kMade, kOther, kSent),
       "it frees memory that may hold a reference as a part of it"},
      {absl::StrCat("static void other_end(struct fuse_args *args, int err) {"
                    "  unsigned long at = (unsigned long)args;"
                    "  kfree((void *)at);"
                    "}",
                    kMade, kOther, kSent),
       "it frees memory that may hold a reference as a part of it"},
      // One that sends again, for another to end.
      {absl::StrCat(kNothing,
                    "static void first_end(struct fuse_args *args, int err) {"
                    "  args->end = other_end;"
                    "  err = fuse_simple_background(0, args);"
                    "  if (err) fuse_read_end(args, err);"
                    "}",
                    kMade, "  ia->args.end = first_end;", kSent),
       kLeft},
      {absl::StrCat(kNothing, kMade, kOther, "  ia->args.end = fuse_read_end;",
                    kSent),
       "it says twice what ends a request"},
      {absl::StrCat(kMade, "  ia->args.end = (void *)0;", kSent), kUnsaid},
      // The memory is another's, and so is not its to free.
      {absl::StrCat(kNothing,
                    "void more(struct fuse_io_args *ia, struct fuse_file *ff) {"
                    "  ia->ff = fuse_file_get(ff);",
                    kOther, kSent),
       kLeft},
      {absl::StrCat("void more(struct fuse_io_args *ia, struct fuse_file *ff) {"
                    "  ia->ff = fuse_file_get(ff);",
                    kSent),
       kUnsaid},
  });
  ExpectShown(absl::StrCat(kMade,
                           "  ia->args.end = fuse_read_end;"
                           "  ia->args.end = fuse_read_end;",
                           kSent));
  // That of a release has none, whether it could be sent or not.
  EXPECT_THAT(
      Follow(
          With(With(kFile, "static void fuse_file_put(",
                    "static void release_end(struct fuse_args *args, int e) {"
                    "  struct fuse_release_args *ra = (void *)((char *)args -"
                    "      __builtin_offsetof(struct fuse_release_args, args));"
                    "  kfree(ra);"
                    "}"
                    "static void fuse_file_put("),
               "if (args) send(args);",
               "if (args) { args->end = release_end;"
               "  if (fuse_simple_background(0, args)) release_end(args, 1);"
               "}"))
          .refused,
      IsEmpty());
  // Until Linux 7.1 it is given the mount before the request.
  std::vector<std::pair<std::string_view, std::string_view>> mount = {
      {"(*end)(", "(*end)(int, "},
      {"fuse_read_end(struct", "fuse_read_end(int fm, struct"},
      {"fuse_read_end(&", "fuse_read_end(0, &"}};
  EXPECT_THAT(Follow(absl::StrReplaceAll(kFile, mount), kIomap,
                     absl::StrReplaceAll(kTypes, mount))
                  .refused,
              IsEmpty());
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, WhoTakesMemoryFromAListHasItsReference) {
  constexpr std::string_view kLeft = "may end with a reference that nobody has";
  constexpr std::string_view kList =
      "struct list_head { struct list_head *next, *prev; };"
      "struct queued { struct fuse_io_args ia; struct list_head entry; };"
      "void list_del(struct list_head *entry);"
      "void list_del_init(struct list_head *entry);";
  constexpr std::string_view kTake = "void more(struct queued *one) {";
  for (std::string_view takes :
       {"  list_del(&one->entry);", "  list_del_init(&one->entry);"}) {
    ExpectShown(absl::StrCat(kList, kTake, takes,
                             "  fuse_read_end(&one->ia.args, 0);}"));
    ExpectRefused(Additions{
        {absl::StrCat(kList, kTake, takes,
                      "  if (ask()) fuse_read_end(&one->ia.args, 0);}"),
         kLeft},
        {absl::StrCat(kList, kTake, takes,
                      "  if (ask()) fuse_simple_background(0, &one->ia.args);"
                      "  else fuse_read_end(&one->ia.args, 0);}"),
         kLeft},
        // The entry is in a struct of its own.
        {absl::StrCat(kList,
                      "struct far { struct queued one; };"
                      "void more(struct far *far, struct fuse_file *ff) {"
                      "  fuse_file_put(fuse_file_get(ff));",
                      With(takes, "one->", "far->one."), "}"),
         kLeft},
    });
  }
  // One with no reference.
  ExpectShown(absl::StrCat(
      kList,
      "struct plain { int n; struct list_head entry; };"
      "void more(struct plain *one, struct fuse_file *ff) {"
      "  fuse_file_get(ff); list_del(&one->entry); fuse_file_put(ff);"
      "}"));
  // What the entry is in is not said, is a part of more, or is not followed.
  constexpr std::string_view kUnknown =
      "it takes from a list what may have a reference, and is not followed";
  constexpr std::string_view kDrops = "  fuse_file_put(fuse_file_get(ff));}";
  ExpectRefused(Additions{
      {absl::StrCat(kList,
                    "void more(struct list_head *at, struct fuse_file *ff) {"
                    "  list_del(at);",
                    kDrops),
       kUnknown},
      {absl::StrCat(kList,
                    "struct part { int n; struct list_head entry; };"
                    "struct whole { struct fuse_io_args ia; struct part in; };"
                    "void more(struct part *one, struct fuse_file *ff) {"
                    "  list_del(&one->entry);",
                    kDrops),
       kUnknown},
      {absl::StrCat(kList,
                    "void more(struct fuse_file *ff) {"
                    "  list_del(&((struct queued *)0)->entry);",
                    kDrops),
       kUnknown},
  });
}

// Who is given memory with a reference may keep it, also where the reference
// was only just stored, or a variable leads to the memory.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, WhoIsNotReadGetsNoMemoryWithAReference) {
  constexpr std::string_view kMade =
      "void looks(void *at), logs(struct fuse_args *args);"
      "struct box { void *in; };"
      "void more(struct fuse_file *ff) {"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (!ia) return;"
      "  ia->args.end = fuse_read_end;"
      "  ia->ff = fuse_file_get(ff);";
  for (const auto &[gives, to] :
       std::vector<std::pair<std::string_view, std::string_view>>{
           {"  logs(&ia->args);}", "logs"},
           {"  struct box box = {ia}; looks(&box);}", "looks"}}) {
    std::string why = absl::StrCat("it gives memory with a reference to ", to,
                                   ", whose source is not here");
    ExpectRefused(Additions{{absl::StrCat(kMade, gives), why}});
  }
  // A variable that the reference is given by is none.
  ExpectShown(absl::StrCat(
      kMade,
      "  int n = 0; looks(&n);"
      "  if (fuse_simple_background(0, &ia->args)) fuse_read_end(&ia->args, 0);"
      "}"));
}

// A request with a handle is given only to who is known to wait for it, or has
// a reference of its own.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, WhoMayNotWaitGetsNoHandleWithoutAReference) {
  constexpr std::string_view kAlone =
      "it sends a request with a handle and does not wait, and its memory has "
      "no reference to the object";
  constexpr std::string_view kSenders =
      "struct fuse_req { struct fuse_args *args; }; struct in { int fh; };"
      "void fuse_send_one(struct fuse_req *req);"
      "struct fuse_req *fuse_get_req(struct fuse_args *args);"
      "extern int (*by_pointer)(struct fuse_args *args);"
      "int unread(struct fuse_args *args);"
      "int replies(struct fuse_args *args) {"
      "  fuse_send_one(fuse_get_req(args)); return 0;"
      "}"
      "int waits(struct fuse_args *args) { return fuse_simple_request(args); }"
      "void more(struct inode *inode) {"
      "  struct fuse_args args = {};"
      "  struct fuse_file *ff = fuse_write_file_get(inode);"
      "  if (!ff) return;";
  constexpr std::string_view kPut = "  fuse_file_put(ff);";
  for (std::string_view sends : {"by_pointer", "unread", "replies"}) {
    std::string send = absl::StrCat("  ", sends, "(&args);");
    ExpectShown(absl::StrCat(kSenders, send, kPut, "}"));
    ExpectRefused(Additions{
        {absl::StrCat(kSenders, "  args.nodeid = ff->fh;", send, kPut, "}"),
         kAlone},
        {absl::StrCat(kSenders, "  struct in in = {.fh = ff->fh};",
                      "  args.in = &in;", send, kPut, "}"),
         kAlone},
        {absl::StrCat(kSenders, "  args.nodeid = ff->fh;", kPut, send, "}"),
         kAlone}});
  }
  ExpectShown(absl::StrCat(kSenders, "  args.nodeid = ff->fh; waits(&args);",
                           kPut, "}"));
  // As fuse_simple_request itself does.
  ExpectShown(absl::StrCat(
      "int known(struct fuse_args *args);", kSenders,
      "  args.nodeid = ff->fh; known(&args);", kPut,
      "}"
      "void fuse_send_one(struct fuse_req *req) { ask(); }"
      "void __fuse_request_send(struct fuse_req *req) { fuse_send_one(req); }"
      "int known(struct fuse_args *args) {"
      "  __fuse_request_send((struct fuse_req *)0); return 0;"
      "}"));
  // A request that is not followed may be any.
  constexpr std::string_view kAny = "  fuse_send_one((struct fuse_req *)0);";
  ExpectShown(
      absl::StrCat(kSenders, "  args.nodeid = ff->fh;", kAny, kPut, "}"));
  ExpectRefused(Additions{
      {absl::StrCat(kSenders, "  args.nodeid = ff->fh;", kPut, kAny, "}"),
       "it sends a request after the object whose handle it read was "
       "dropped"}});
  // What ends a request may send another, and is given one that is over.
  constexpr std::string_view kEnds =
      "void over(struct fuse_args *args, int e);";
  std::string ends = absl::StrCat(
      kEnds, kSenders, "  args.nodeid = ff->fh; waits(&args); over(&args, 0);",
      kPut,
      "}"
      "void over(struct fuse_args *args, int e) {"
      "  fuse_send_one((struct fuse_req *)0);"
      "}");
  ExpectShown(absl::StrCat(
      ends, "void sets(struct fuse_args *args) { args->end = over; }"));
  ExpectRefused(Additions{
      {absl::StrCat(ends,
                    "void sets(struct fuse_args *args) { args->in = over; }"),
       kAlone}});
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, AHandleIsOnlyStoredInAField) {
  constexpr std::string_view kUsed =
      "`ff->fh` is a handle that is used in another way than to store it in a "
      "field";
  constexpr std::string_view kCopied = "copies a struct with a handle in it";
  constexpr std::string_view kAsks =
      "struct in { int fh; }; void looks(int fh);"
      "void more(struct fuse_file *ff) {"
      "  struct fuse_args args = {};";
  for (const auto &[uses, why] :
       std::vector<std::pair<std::string_view, std::string_view>>{
           {"  looks(ff->fh);", kUsed},
           {"  args.nodeid = ff->fh + 1;", kUsed},
           {"  args.nodeid |= ff->fh;", kUsed},
           {"  int fh = ff->fh; args.nodeid = fh;", kUsed},
           {"  int *at = &ff->fh; args.nodeid = *at;", kUsed},
           {"  struct fuse_file copy = *ff; args.nodeid = copy.fh;", kCopied},
           {"  struct in in = {.fh = ff->fh}, copy = in; args.in = &copy;",
            kCopied}}) {
    ExpectRefused(Additions{
        {absl::StrCat(kAsks, uses, "  fuse_simple_request(&args);}"), why}});
  }
  ExpectShown(absl::StrCat(kAsks,
                           "  struct in in = {}, copy = in;"
                           "  in.fh = ff->fh; args.in = &in;"
                           "  fuse_simple_request(&args);}"));
}

// Where others have the memory of a request, they said what ends it; but not
// where this path then says something else.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, WhatEndsARequestIsKnownWhereItIsSaidAgain) {
  constexpr std::string_view kUnsaid = "has not said what ends its request";
  constexpr std::string_view kSend =
      "  err = fuse_simple_background(0, args);"
      "  if (err) fuse_read_end(args, err);"
      "}";
  constexpr std::string_view kQueued =
      "struct list_head { struct list_head *next, *prev; };"
      "struct queued { struct fuse_io_args ia; struct list_head entry; };"
      "void list_del(struct list_head *entry);"
      "extern void (*others)(struct fuse_args *, int);"
      "void more(struct queued *one) {"
      "  struct fuse_args *args = &one->ia.args; int err;";
  constexpr std::string_view kTake = "  list_del(&one->entry);";
  constexpr std::string_view kAgain =
      "extern void (*others)(struct fuse_args *, int);"
      "static void first_end(struct fuse_args *args, int err) {";
  constexpr std::string_view kFirst =
      "void more(struct fuse_file *ff) {"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (!ia) return;"
      "  ia->ff = fuse_file_get(ff);"
      "  ia->args.end = first_end;"
      "  int err = fuse_simple_background(0, &ia->args);"
      "  if (err) fuse_read_end(&ia->args, err);"
      "}";
  ExpectShown(absl::StrCat(kAgain, kSend, kFirst));
  ExpectShown(absl::StrCat(kQueued, kTake, kSend));
  for (std::string_view says :
       {"  args->end = others;", "  args->end = (void *)0;",
        "  *args = (struct fuse_args){.end = others};"}) {
    ExpectRefused(Additions{
        {absl::StrCat(kAgain, says, kSend, kFirst), kUnsaid},
        {absl::StrCat(kQueued, kTake, says, kSend), kUnsaid},
        {absl::StrCat(kQueued, says, kTake, kSend), kUnsaid},
    });
    ExpectShown(absl::StrCat(kQueued, kTake, says,
                             "  args->end = fuse_read_end;", kSend));
  }
  // It is not seen of which it is said, or that it is.
  ExpectRefused(Additions{
      {absl::StrCat(kQueued, kTake, "  args[ask()].end = fuse_read_end;",
                    kSend),
       kUnsaid},
      {"void more(struct fuse_io_args *ia, struct fuse_file *ff) {"
       "  void (**at)(struct fuse_args *, int) = &ia->args.end;"
       "  fuse_file_put(fuse_file_get(ff));"
       "}",
       "is the address of a field that is followed by its name"},
  });
}

// Memory with a reference is followed into whatever function it is given to.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, WhoIsGivenMemoryWithAReferenceIsFollowed) {
  constexpr std::string_view kMade =
      "void more(struct fuse_file *ff) {"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (!ia) return;"
      "  ia->ff = fuse_file_get(ff);"
      "  schedule();";
  constexpr std::string_view kEnds = "  fuse_read_end(&ia->args, 0);}";
  constexpr std::string_view kFills =
      "static void fill(struct fuse_args *args) { args->nodeid = 1; }";
  ExpectShown(absl::StrCat(kFills, kMade, "  fill(&ia->args);", kEnds));
  // What had its reference dropped is freed by another function.
  ExpectShown(
      "static void drop(struct fuse_io_args *ia) { kfree(ia); }"
      "void more(struct fuse_io_args *ia) {"
      "  if (ia->ff) fuse_file_put(ia->ff);"
      "  drop(ia);"
      "}");
  ExpectRefused(Additions{
      {absl::StrCat(kFills, kMade, "  fill(&ia->args);}"),
       "may end with a reference that nobody has"},
      {absl::StrCat("static void drop(struct fuse_io_args *ia) { kfree(ia); }",
                    kMade, "  drop(ia);}"),
       "it frees fuse_io_args.ff, which may hold a reference"},
      {absl::StrCat(kMade, "  send(&ia->args);}"),
       "it gives memory with a reference to send, whose source is not here"},
      {absl::StrCat("extern void (*call)(struct fuse_io_args *);", kMade,
                    "  call(ia);}"),
       "it gives memory with a reference to a function that is not known"},
      {absl::StrCat(kMade, "  fuse_simple_background(0, (void *)0); }"),
       "it sends a request that is not followed"},
      {absl::StrCat("void keep(struct fill *data);", kMade,
                    "  struct fill data = {.ia = ia}; keep(&data);}"),
       "whose source is not here"},
      {absl::StrCat(kMade, R"(  asm volatile("" : : "r"(ia));})"),
       "gives a reference to assembly"},
  });
}

// A request that has the handle of an object goes out while somebody keeps that
// object: its RELEASE goes out once nobody does.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReferencesTest, NoRequestHasTheHandleOfAnObjectThatNobodyKeeps) {
  constexpr std::string_view kNobody =
      "it reads the handle of an object that nobody keeps";
  constexpr std::string_view kLate =
      "it sends a request after the object whose handle it read was dropped";
  constexpr std::string_view kAlone =
      "it sends a request with a handle and does not wait, and its memory has "
      "no reference to the object";
  constexpr std::string_view kListed =
      "void more(struct inode *inode) {"
      "  struct fuse_args args = {};"
      "  struct fuse_file *ff = fuse_write_file_get(inode);"
      "  if (!ff) return;";
  constexpr std::string_view kMade =
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (!ia) return;"
      "  ia->args.end = fuse_read_end;"
      "  ia->args.nodeid = ff->fh;";
  constexpr std::string_view kSent =
      "  if (fuse_simple_background(0, &ia->args)) fuse_read_end(&ia->args, 0);"
      "}";
  ExpectShown(absl::StrCat(kListed,
                           "  args.nodeid = ff->fh;"
                           "  fuse_simple_request(&args);"
                           "  fuse_file_put(ff);"
                           "}"));
  // Who calls, or the VFS, has one.
  for (std::string_view has :
       {"void more(struct fuse_file *ff) {",
        "void more(struct file *file) {"
        "  struct fuse_file *ff = file->private_data;"}) {
    ExpectShown(absl::StrCat(has,
                             "  struct fuse_args args = {};"
                             "  fuse_file_put(fuse_file_get(ff));"
                             "  args.nodeid = ff->fh;"
                             "  fuse_simple_request(&args);"
                             "}"));
    ExpectShown(
        absl::StrCat(has, kMade, "  ia->ff = fuse_file_get(ff);", kSent));
    ExpectRefused(Additions{{absl::StrCat(has, kMade, kSent), kAlone}});
  }
  // Memory of who calls has one, and keeps it also where this path no longer
  // knows that memory.
  constexpr std::string_view kTheirs =
      "void more(struct fuse_io_args *ia, struct queue *queue, int n) {"
      "  struct fuse_args args = {};"
      "  struct fuse_file *ff = ia->ff;";
  constexpr std::string_view kAsks =
      "  args.nodeid = ff->fh;"
      "  fuse_simple_request(&args);"
      "  fuse_simple_request((void *)0);"
      "}";
  ExpectShown(absl::StrCat(kTheirs, kAsks));
  // Memory that leads to itself goes nowhere by that.
  ExpectShown(
      "struct list_head { struct list_head *next, *prev; };"
      "struct queued { struct fuse_io_args ia; struct list_head entry; };"
      "void more(struct queued *one) {"
      "  struct fuse_args args = {};"
      "  one->entry.next = &one->entry;"
      "  args.nodeid = one->ia.ff->fh;"
      "  fuse_simple_request(&args);"
      "}");
  ExpectShown(absl::StrCat("struct queue { struct fuse_io_args *last; };",
                           kTheirs,
                           "  ia = queue->last; ff = ia->ff; ia = (void *)0;"
                           "  while (n) n = ask();",
                           kAsks));
  // It is given on with the reference that it has.
  for (std::string_view has :
       {"void more(struct queued *one, struct queue *queue,"
        "          struct fuse_file *ff) {"
        "  list_del(&one->entry); fuse_file_put(fuse_file_get(ff));"
        "  struct fuse_io_args *ia = &one->ia;",
        "void more(struct fuse_io_args *ia, struct queue *queue,"
        "          struct fuse_file *ff) {"
        "  ia->ff = fuse_file_get(ff);"
        "  ia->args.end = fuse_read_end;"
        "  ask();"}) {
    ExpectShown(absl::StrCat(
        "struct list_head { struct list_head *next, *prev; };"
        "struct queued { struct fuse_io_args ia; struct list_head entry; };"
        "struct queue { struct fuse_io_args *last; };"
        "void list_del(struct list_head *entry);",
        has, "  queue->last = ia;}"));
  }
  // The file is asked again for what it has, as by a function that fills.
  constexpr std::string_view kFills =
      "static void fill(struct fuse_io_args *ia, struct file *file) {"
      "  struct fuse_file *ff = file->private_data;"
      "  ia->args.nodeid = ff->fh;"
      "}";
  constexpr std::string_view kFilled =
      "void more(struct file *file, struct file *other) {"
      "  struct fuse_file *ff = file->private_data;"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (!ia) return;"
      "  ask();"
      "  ia->args.end = fuse_read_end;";
  constexpr std::string_view kHolds = "  ia->ff = fuse_file_get(ff);";
  ExpectShown(
      absl::StrCat(kFills, kFilled, "  fill(ia, file);", kHolds, kSent));
  ExpectRefused(Additions{
      {absl::StrCat(kFills, kFilled, "  fill(ia, other);", kHolds, kSent),
       kAlone},
      {absl::StrCat(kFills, kFilled, "  fill(ia, file);", kSent), kAlone},
      {absl::StrCat(kListed,
                    "  fuse_file_put(ff);"
                    "  args.nodeid = ff->fh;"
                    "  fuse_simple_request(&args);"
                    "}"),
       kNobody},
      {absl::StrCat(kListed,
                    "  args.nodeid = ff->fh;"
                    "  fuse_file_put(ff);"
                    "  fuse_simple_request(&args);"
                    "}"),
       kLate},
      {"int more(struct inode *inode) { return inode->files->fh; }", kNobody},
      {"extern struct fuse_args others;"
       "void more(struct fuse_file *ff) { others.nodeid = ff->fh; }",
       "it stores a handle in memory that is not followed"},
      {"int more(struct fuse_file *all, int n) { return all[n].fh; }",
       "it reads the handle of an object that is not followed"},
      // What has the reference is somebody else's once it is sent.
      {absl::StrCat(kListed, kMade, "  ia->ff = ff;",
                    "  int err = fuse_simple_background(0, &ia->args);"
                    "  if (err) fuse_read_end(&ia->args, 0);"
                    "  args.nodeid = ff->fh;"
                    "}"),
       kNobody},
      // The reference that memory had is dropped.
      {"static void last_end(struct fuse_args *args, int err) {"
       "  struct fuse_io_args *ia = (void *)((char *)args -"
       "      __builtin_offsetof(struct fuse_io_args, args));"
       "  struct fuse_file *ff = ia->ff;"
       "  fuse_file_put(ff);"
       "  kfree(ia);"
       "  ask();"
       "  struct fuse_args more = {.nodeid = ff->fh};"
       "  fuse_simple_request(&more);"
       "}"
       "void more(struct fuse_file *ff) {"
       "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
       "  if (!ia) return;"
       "  ia->ff = fuse_file_get(ff);"
       "  ia->args.end = last_end;"
       "  if (fuse_simple_background(0, &ia->args)) last_end(&ia->args, 0);"
       "}",
       kNobody},
  });
  // What is in other memory that the request leads to, or the reference is to
  // another object.
  constexpr std::string_view kTwo =
      "struct in { int fh; };"
      "void more(struct fuse_file *ff, struct fuse_file *other) {"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (!ia) return;"
      "  ia->args.end = fuse_read_end;";
  ExpectRefused(Additions{
      {absl::StrCat(kTwo,
                    "  struct in in = {.fh = ff->fh};"
                    "  ia->args.in = &in;",
                    kSent),
       kAlone},
      {absl::StrCat(kTwo,
                    "  struct in *in = kzalloc_noprof(sizeof(*in), 0);"
                    "  if (!in) { kfree(ia); return; }"
                    "  in->fh = ff->fh;"
                    "  ia->args.in = in;",
                    kSent),
       kAlone},
      {absl::StrCat(kTwo,
                    "  ia->args.nodeid = ff->fh;"
                    "  ia->ff = fuse_file_get(other);",
                    kSent),
       kAlone},
      // Memory that was sent keeps it no more.
      {absl::StrCat(kTwo,
                    "  ia->ff = fuse_file_get(ff);"
                    "  struct fuse_args args = {};"
                    "  if (fuse_simple_background(0, &ia->args)) {"
                    "    fuse_read_end(&ia->args, 0);"
                    "    return;"
                    "  }"
                    "  args.nodeid = ia->ff->fh;"
                    "  fuse_simple_request(&args);"
                    "}"),
       kNobody},
  });
  // A function that the count is no matter of sends it.
  constexpr std::string_view kSends =
      "static void sends(struct fuse_io_args *ia) {"
      "  ask();"
      "  if (fuse_simple_background(0, &ia->args)) ask();"
      "}";
  ExpectRefused(
      Additions{{absl::StrCat(kSends, "void more(struct fuse_file *ff) {",
                              kMade, "  sends(ia); }"),
                 kAlone}});
  // What was queued is no more this path's, as another request is sent.
  ExpectShown(
      absl::StrCat("struct queue { struct fuse_io_args *last, *next; };"
                   "void more(struct queue *queue, struct fuse_file *ff) {",
                   kMade,
                   "  ia->ff = fuse_file_get(ff);"
                   "  ask();"
                   "  queue->last = ia;"
                   "  struct fuse_io_args *next = queue->next;"
                   "  if (fuse_simple_background(0, &next->args))"
                   "    fuse_read_end(&next->args, 0);"
                   "}"));
  // Nor has one that was queued what a variable has for a later request.
  constexpr std::string_view kVariable =
      "struct in { int fh; };"
      "void more(struct fuse_io_args *next, struct fuse_file *ff) {"
      "  struct in in = {.fh = ff->fh};"
      "  struct fuse_args args = {.in = &in};";
  constexpr std::string_view kNext =
      "  if (fuse_simple_background(0, &next->args))"
      "    fuse_read_end(&next->args, 0);"
      "  fuse_simple_request(&args);"
      "}";
  ExpectShown(absl::StrCat(kVariable, kNext));
  // Nor where its address was only used to store in it.
  constexpr std::string_view kClears =
      "struct in; void *memset(void *at, int to, size_t n);"
      "extern int others[2], *kept; static void clear(struct in *in);";
  for (std::string_view clears :
       {"  memset(&in, 0, sizeof(in));", "  clear(&in);"}) {
    ExpectShown(absl::StrCat(kClears, kVariable, clears, "  in.fh = ff->fh;",
                             kNext,
                             "void clear(struct in *in) {"
                             "  in->fh = 0; kept = &others[1];"
                             "}"));
  }
  constexpr std::string_view kLater =
      "struct in { int fh; };"
      "void more(struct fuse_io_args *next, struct fuse_file *ff) {"
      "  struct in in = {};"
      "  struct fuse_args args = {.in = &in};";
  ExpectRefused(Additions{
      {absl::StrCat("extern void *kept;", kVariable, "  kept = &in;", kNext),
       kAlone}});
  for (const auto &[declared, called, defined] :
       std::vector<std::array<std::string_view, 3>>{
           {"extern void (*keep)(void *);", "  keep(&in);", ""},
           {"void keep(void *in);", "  keep(&in);", ""},
           {"static void keep(int n, ...);", "  keep(0, &in);",
            "void keep(int n, ...) {}"},
           {"extern void *kept; static void keep(struct in *in);",
            "  keep(&in);", "void keep(struct in *in) { kept = in; }"},
           {"extern void *kept; static void keep(struct in *in);",
            "  keep(&in);", "void keep(struct in *in) { kept = &in->fh; }"},
           {"extern int *kept; struct all { int all[2]; };"
            "static void keep(struct all *in);",
            "  keep((struct all *)&in);",
            "void keep(struct all *in) { kept = in->all; }"},
       }) {
    ExpectRefused(
        Additions{{absl::StrCat("struct in;", declared, kLater, called,
                                "  in.fh = ff->fh;", kNext, defined),
                   kAlone}});
  }
  // Nor has one that is sent once the request with that ended.
  ExpectShown(absl::StrCat(
      "static void fill(struct fuse_args *args, void *in) { args->in = in; }"
      "struct in { int fh; };"
      "void more(struct fuse_io_args *next, struct fuse_file *ff) {"
      "  struct in in = {.fh = ff->fh};"
      "  struct fuse_args args = {};"
      "  fill(&args, &in);"
      "  fuse_simple_request(&args);"
      "  if (fuse_simple_background(0, &next->args))"
      "    fuse_read_end(&next->args, 0);"
      "}"));
  ExpectRefused(Additions{
      {absl::StrCat(kVariable, "  next->args.in = &in;", kNext), kAlone},
      {absl::StrCat("void set(struct fuse_args *args, void *in) {"
                    "  args->in = in;"
                    "}",
                    kVariable, "  set(&next->args, &in);", kNext),
       kAlone},
      {absl::StrCat("void set(struct fuse_args *args, void *in);", kVariable,
                    "  set(&next->args, &in);", kNext),
       kAlone},
      {absl::StrCat(kVariable,
                    "  void *all[2]; all[ask()] = &in; next->args.in = all[0];",
                    kNext),
       kAlone}});
  // The same where that is in the next round of write-back.
  ExpectShown(
      "struct queue { struct fuse_io_args *last, *next; };"
      "static void add(struct fuse_io_args *ia, struct inode *inode) {"
      "  struct queue *queue = inode->queue;"
      "  queue->last = ia;"
      "  struct fuse_io_args *next = queue->next;"
      "  if (fuse_simple_background(0, &next->args))"
      "    fuse_read_end(&next->args, 0);"
      "}"
      "static int more_range(struct wpc *wpc) {"
      "  struct fill *data = wpc->priv;"
      "  if (!data->ff) data->ff = fuse_write_file_get(wpc->inode);"
      "  if (!data->ff) return -5;"
      "  if (data->ia) add(data->ia, wpc->inode);"
      "  data->ia = (void *)0;"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (!ia) return -12;"
      "  ia->args.nodeid = data->ff->fh;"
      "  ia->ff = data->ff;"
      "  fuse_file_get(ia->ff);"
      "  ia->args.end = fuse_read_end;"
      "  data->ia = ia;"
      "  return 0;"
      "}"
      "static int more_submit(struct wpc *wpc, int error) {"
      "  struct fill *data = wpc->priv;"
      "  if (data->ia) add(data->ia, wpc->inode);"
      "  if (data->ff) fuse_file_put(data->ff);"
      "  return error;"
      "}"
      "static const struct wpc_ops more_ops = {"
      "  .range = more_range, .submit = more_submit,"
      "};"
      "static int more_writepages(struct file *file) {"
      "  struct fill data = {};"
      "  struct wpc wpc = { .ops = &more_ops, .priv = &data };"
      "  return iomap_writepages(&wpc);"
      "}"
      "static const struct address_space_operations more_aops = {"
      "  .writepages = more_writepages, .direct_IO = fuse_direct_IO,"
      "};");
  // Memory that another function makes is known to have no reference.
  ExpectShown(
      "static void free_end(struct fuse_args *args, int err) {"
      "  struct fuse_io_args *ia = (void *)((char *)args -"
      "      __builtin_offsetof(struct fuse_io_args, args));"
      "  kfree(ia);"
      "}"
      "static struct fuse_io_args *make(void) {"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  return ia;"
      "}"
      "static void sends(struct fuse_io_args *ia, struct kiocb *iocb) {"
      "  struct fuse_file *ff = iocb->ki_filp->private_data;"
      "  ia->args.nodeid = ff->fh;"
      "  ia->args.end = free_end;"
      "  if (fuse_simple_background(0, &ia->args)) free_end(&ia->args, 0);"
      "}"
      "void more(struct kiocb *iocb) {"
      "  struct fuse_io_args *ia = make();"
      "  if (ia) sends(ia, iocb);"
      "}");
  // That a kiocb's file is the VFS's until its I/O ended is not asked here.
  ExpectShown(absl::StrCat(kSends,
                           "void more(struct kiocb *iocb) {"
                           "  struct file *file = iocb->ki_filp;"
                           "  struct fuse_file *ff = file->private_data;",
                           kMade, "  sends(ia); }"));
}

// From Linux 7.4 on fs/fuse asks whether the VFS has the file before it drops
// the reference of one that finish_open failed for.
TEST(ReferencesTest, AFileThatIsOpenedIsReleasedByTheVfs) {
  constexpr std::string_view kDrops = "  if (err) fuse_file_release(ff);\nout:";
  constexpr std::string_view kUnopened =
      "  if (err && !(file->f_mode & 524288)) fuse_file_release(ff);\nout:";
  constexpr std::string_view kTable = R"(
struct inode_operations {
  int (*atomic_open)(struct file *);
  int (*tmpfile)(struct inode *, struct file *);
  int (*permission)(struct inode *);
};
static int fuse_permission(struct inode *dir) { return ask(); }
static int fuse_tmpfile(struct inode *dir, struct file *file) {
  return fuse_create_open(file);
}
static const struct inode_operations fuse_dir_inode_operations = {
  .atomic_open = fuse_create_open,
  .tmpfile = fuse_tmpfile,
  .permission = fuse_permission,
};
)";
  constexpr std::string_view kLeft = "may end with a reference that nobody has";
  std::string by_mode =
      absl::StrCat(With(With(kFile, kDrops, kUnopened), "int fuse_create_open(",
                        "static int fuse_create_open("),
                   kTable);
  EXPECT_THAT(Follow(by_mode).refused, IsEmpty());
  // Nor does one have to ask whether it failed.
  EXPECT_THAT(Follow(With(by_mode, "err && !(file", "!(file")).refused,
              IsEmpty());
  // A file of nobody's is not followed, but it is refused.
  EXPECT_THAT(Follow(absl::StrCat(by_mode,
                                  "extern struct file spare;"
                                  "int more(struct fuse_file *ff) {"
                                  "  fuse_file_get(ff);"
                                  "  int err = finish_open(&spare);"
                                  "  if (spare.f_mode & 524288) err = 0;"
                                  "  fuse_file_put(ff);"
                                  "  return err;"
                                  "}"))
                  .refused,
              ElementsAre(HasSubstr("disallowed address-of on tracked object"),
                          HasSubstr("global variable of tracked type")));
  // It fails before the file is opened.
  std::string before = With(by_mode, "  err = finish_open(file);",
                            "  err = ask() ? -22 : finish_open(file);");
  EXPECT_THAT(Follow(before).refused, IsEmpty());
  // One of who calls it may have another file than a new one.
  EXPECT_THAT(Follow(absl::StrCat(before,
                                  "int more(struct file *file) {"
                                  "  return fuse_create_open(file);"
                                  "}"))
                  .refused,
              Contains(HasSubstr(absl::StrCat("more: it ", kLeft))));
  // The other way round, and by another bit.
  for (std::string_view asks :
       {"(file->f_mode & 524288)", "!(file->f_mode & 262144)",
        "!(file->flags & 524288)"}) {
    EXPECT_THAT(Follow(With(by_mode, "!(file->f_mode & 524288)", asks)).refused,
                Contains(HasSubstr(kLeft)))
        << asks;
  }
}

TEST(ReferencesTest, OneThatIsTakenMayBeDropped) {
  ExpectShown(
      "void more(struct fuse_file *ff) {"
      "  fuse_file_get(ff);"
      "  if (ask()) schedule();"
      "  fuse_file_put(ff);"
      "}");
  ExpectShown(
      "void more(struct inode *inode) {"
      "  struct fuse_file *ff = fuse_write_file_get(inode);"
      "  if (ff) fuse_file_put(ff);"
      "}");
  ExpectShown(
      "void more(struct inode *inode) {"
      "  for (int i = 0; i < 9; i++) {"
      "    struct fuse_file *ff = fuse_write_file_get(inode);"
      "    if (!ff) continue;"
      "    fuse_file_put(ff);"
      "  }"
      "}");
  ExpectShown(
      "int more(struct fuse_file *ff) { return refcount_read(&ff->count); }");
  // To free no memory drops nothing.
  ExpectShown(
      "void more(struct fuse_file *ff) {"
      "  fuse_file_get(ff);"
      "  kfree((void *)0);"
      "  fuse_file_put(ff);"
      "}");
  // By each way of a conditional operator and of a statement expression.
  ExpectShown(
      "void more(struct fuse_file *ff, struct fuse_file *other) {"
      "  struct fuse_file *one = ask() ? ff : other;"
      "  struct fuse_file *same = ({ fuse_file_get(one); one; });"
      "  fuse_file_put(same);"
      "}");
  // A path that is not taken, by what is known on it.
  ExpectShown(
      "void more(struct fuse_file *ff) {"
      "  int mine = 0;"
      "  if (ask()) { fuse_file_get(ff); mine = 1; }"
      "  if (mine == 1 && !(mine != 1)) fuse_file_put(ff);"
      "}");
}

TEST(ReferencesTest, WhoHasNotTheFirstReferenceDoesNotChangeWhatIsSent) {
  constexpr std::string_view kWithout =
      "without the reference that the object was made with";
  ExpectRefused(Additions{
      {"void more(struct fuse_file *ff) { ff->args->args.opcode = 0; }",
       kWithout},
      {"void more(struct fuse_file *ff) { ff->args = 0; }", kWithout},
      {"void more(struct fuse_file *ff) { kfree(ff->args); }", kWithout},
      {"void more(struct fuse_file *ff) { send(&ff->args->args); }", kWithout},
      {"struct has { struct fuse_args *args; };"
       "void more(struct fuse_file *ff, struct has *has) {"
       "  has->args = &ff->args->args;"
       "}",
       "it stores fuse_file.args in other memory"},
      {"void more(struct fuse_file *all, int n) { all[n].args->flags = 0; }",
       "loads fuse_file.args of memory that is not followed"},
      {"void more(struct fuse_file *all, int n) { all[n].args = 0; }",
       "stores in fuse_file.args of memory that is not followed"},
  });
  // What it reads of it, and what it stores in it of itself.
  ExpectShown("int more(struct fuse_file *ff) { return ff->args->flags; }");
}

TEST(ReferencesTest, AFileHasTheFirstReferenceOfOneObject) {
  constexpr std::string_view kWithout =
      "in a file without the reference that the object was made with";
  ExpectRefused(Changes{
      // open drops it, and the VFS is told that the file is open.
      {"  if (err) fuse_file_release(ff);\n  return err;",
       "  if (err) fuse_file_release(ff);\n  return 0;", "may return 0"},
      {"  err = ask();\n  if (err) fuse_file_release(ff);",
       "  err = ask();\n  if (ask()) fuse_file_release(ff);", "may return 0"},
      // The VFS releases what finish_open opened.
      {"  if (err) fuse_file_release(ff);\nout:",
       "  fuse_file_release(ff);\nout:",
       "without the reference that the object was made with"},
      {"  .direct_IO = fuse_direct_IO,\n", "",
       "it has no direct_IO, so that finish_open may fail"},
  });
  ExpectRefused(Additions{
      {"void more(struct file *file, struct fuse_file *ff) {"
       "  file->private_data = ff;"
       "}",
       kWithout},
      {"void more(struct file *file, struct file *other) {"
       "  other->private_data = file->private_data;"
       "}",
       kWithout},
      {"int more(struct file *file, struct file *other) {"
       "  struct fuse_file *ff = fuse_file_open();"
       "  if (IS_ERR(ff)) return -1;"
       "  file->private_data = ff;"
       "  other->private_data = ff;"
       "  return 0;"
       "}",
       "one object in two files"},
  });
}

TEST(ReferencesTest, OnlyWhoMakesAnObjectSetsItsCount) {
  constexpr std::string_view kSets =
      "sets the count of an object that it did not make, or not to 1";
  ExpectRefused(Changes{
      {"refcount_set(&ff->count, 1)", "refcount_set(&ff->count, 2)", kSets},
      {"  refcount_set(&ff->count, 1);\n",
       "  refcount_set(&ff->count, 1);\n  refcount_set(&ff->count, 1);\n",
       kSets},
  });
  ExpectRefused(Additions{
      {"void more(struct fuse_file *ff) { refcount_set(&ff->count, 1); }",
       kSets},
      {"void more(struct fuse_file *ff) { ff->count.refs--; }",
       "is the count, used in a way that is not followed"},
      {"refcount_t *more(struct fuse_file *ff) { return &ff->count; }",
       "is the count, used in a way that is not followed"},
      {"void more(struct fuse_file *all, int n) {"
       "  refcount_inc(&all[n].count);"
       "}",
       "counts a reference to an object that is not followed"},
      {"struct two { struct fuse_file a; struct fuse_file b; };"
       "void more(struct two *two) {"
       "  refcount_inc(&two->a.count);"
       "  refcount_inc(&two->b.count);"
       "}",
       "two objects in one"},
      {"struct two { struct fuse_file a; struct fuse_file b; };"
       "int more(struct two *two) {"
       "  return two->a.args->flags + two->b.args->flags;"
       "}",
       "two objects in one"},
  });
}

TEST(ReferencesTest, AFieldThatHoldsAReferenceIsFollowedByItsName) {
  ExpectRefused(Additions{
      {"void more(struct fuse_io_args *ia, struct file *file) {"
       "  ia->ff = file->private_data;"
       "}",
       "in fuse_io_args.ff with no reference taken"},
      {"void more(struct fuse_io_args *all, int n, struct file *file) {"
       "  all[n].ff = file->private_data;"
       "}",
       "stores in fuse_io_args.ff of memory that is not followed"},
      {"struct fuse_file **more(struct fuse_io_args *ia) { return &ia->ff; }",
       "is the address of a field that is followed by its name"},
      {"void more(struct fuse_file *ff) {"
       "  struct fuse_release_args **at = &ff->args;"
       "}",
       "is the address of a field that is followed by its name"},
      {"void more(void) { struct fuse_io_args ia; send(&ia.args); }",
       "has a field that holds a reference, and no value"},
      {"void more(void) {"
       "  struct fuse_io_args *ia = kmalloc_noprof(sizeof(*ia), 0);"
       "  if (ia) send(&ia->args);"
       "}",
       "is not known to have 0 in it"},
      {"void more(int n) {"
       "  struct fuse_io_args *ia;"
       "  ia = ({ void *p; p = kmalloc_noprof(n, 0); p; });"
       "  if (ia) send(&ia->args);"
       "}",
       "is not known to have 0 in it"},
      {"void make(void **p, int n);"
       "void more(int n) {"
       "  void *p = (void *)0;"
       "  make(&p, n);"
       "  struct fuse_io_args *ia = p;"
       "  if (ia) send(&ia->args);"
       "}",
       "is not known to have 0 in it"},
      {"void more(struct fuse_file *ff) {"
       "  struct fuse_io_args ia = {.ff = ff};"
       "  send(&ia.args);"
       "}",
       "in fuse_io_args.ff with no reference taken"},
  });
  ExpectShown(
      "void more(void) { struct fuse_io_args ia = {}; send(&ia.args); }");
  ExpectShown("void more(struct fuse_io_args *ia) { ia->ff = (void *)0; }");
  ExpectShown(
      "void more(void) {"
      "  struct fuse_io_args *ia ="
      "      ({ void *p = kzalloc_noprof(sizeof(*ia), 0); p; });"
      "  if (ia) send(&ia->args);"
      "}");
  // What a caller gives is no new memory, and is refused as what it is.
  EXPECT_THAT(
      Follow(absl::StrCat(kFile,
                          "void more(void *p) {"
                          "  struct fuse_io_args *ia = p;"
                          "  send(&ia->args);"
                          "}"))
          .refused,
      ElementsAre(HasSubstr("unverified void * cast to tracked type")));
}

// Two structs with one reference between them would each have it dropped.
TEST(ReferencesTest, AStructThatHoldsAReferenceIsNotCopied) {
  constexpr std::string_view kCopies = "a struct with a reference in it";
  ExpectRefused(Additions{
      {"void more(struct fuse_io_args *a, struct fuse_io_args *b) { *a = *b; }",
       kCopies},
      {"void more(struct fuse_io_args *a) {"
       "  struct fuse_io_args b = *a;"
       "  send(&b.args);"
       "}",
       kCopies},
      {"struct has { struct fuse_io_args ia; };"
       "void more(struct has *a) { struct has b = *a; send(&b.ia.args); }",
       kCopies},
      {"void puts(struct fuse_io_args ia) { send(&ia.args); }"
       "void more(struct fuse_io_args *ia) { puts(*ia); }",
       kCopies},
      {"struct fuse_io_args more(struct fuse_io_args *ia) { return *ia; }",
       kCopies},
      {"void more(struct file *a, struct file *b) { *a = *b; }", kCopies},
      {"void more(struct fuse_io_args *a, struct fuse_io_args *b) {"
       "  __builtin_memcpy(a, b, sizeof(*a));"
       "}",
       kCopies},
      {"void *memmove(void *, const void *, unsigned long);"
       "void more(struct fuse_io_args *a, char *b) {"
       "  memmove(b, a, sizeof(*a));"
       "}",
       kCopies},
      {"void more(struct fuse_file *ff) {"
       "  __builtin_memset(ff, 0, sizeof(*ff));"
       "}",
       kCopies},
  });
}

// What is stored in a field that holds a reference is seen by the field's name.
TEST(ReferencesTest, AFieldThatHoldsAReferenceHasOneName) {
  constexpr std::string_view kElse =
      "has a struct that holds a reference as something else";
  constexpr std::string_view kUnion = "in a union or a struct with no name";
  ExpectRefused(Additions{
      {"void more(struct fuse_io_args *ia, void *p) {"
       "  *(void **)((char *)ia + __builtin_offsetof(struct fuse_io_args, ff)) "
       "= p;"
       "}",
       kElse},
      {"void more(struct fuse_io_args *a, struct fuse_io_args *b) {"
       "  for (int i = 0; i < 4; i++) ((long *)a)[i] = ((long *)b)[i];"
       "}",
       kElse},
      {"void more(struct fuse_io_args *ia, void *p) {"
       "  *(void **)((unsigned long)ia + 8) = p;"
       "}",
       kElse},
      {"struct has { union { struct fuse_file *ff; void *raw; }; };"
       "void more(struct has *has) { fuse_file_put(has->ff); kfree(has); }"
       "void stores(struct has *has, void *p) { has->raw = p; }",
       kUnion},
      {"union has { struct fuse_file *ff; void *raw; };"
       "void more(union has *has) { fuse_file_put(has->ff); kfree(has); }",
       kUnion},
      {"struct holds { struct fuse_file *ff; };"
       "union has { struct holds holds; void *raw; };"
       "void more(struct holds *has) { fuse_file_put(has->ff); kfree(has); }"
       "void stores(union has *has, void *p) { has->raw = p; }",
       kUnion},
  });
}

// Each kind of expression that has a rule, where the path that is not taken, or
// what a value is lost to, would be refused.
TEST(ReferencesTest, WhatIsKnownOfAValueStaysKnown) {
  for (std::string_view never :
       {"int none = !ff; if (!ff) { if (!none) fuse_file_put(ff); }",
        "int none = !ff; if (ff == (void *)0 && !none) fuse_file_put(ff);",
        "if (!ff && (void *)0 != ff) fuse_file_put(ff);",
        "if (NONE) fuse_file_put(ff);",
        "if (-1 == 1 || (ask(), 0)) fuse_file_put(ff);",
        "_Bool no = 0; if (no) fuse_file_put(ff);",
        "int no = {0}; if (no) fuse_file_put(ff);",
        "int all[2] = {1}; if (all[1]) fuse_file_put(ff);",
        "int all[2] = {1, 0}; if (all[1]) fuse_file_put(ff);",
        "union either one = {.a = 0}; if (one.a) fuse_file_put(ff);",
        "struct bits b = {0}; b.yes = 1; if (b.no) fuse_file_put(ff);",
        "if (sizeof(int) == 5) fuse_file_put(ff);",
        "struct two t = {0}; t.a = 1; if (t.b) fuse_file_put(ff);",
        "struct two t[2]={0}; t[0]=t[1]; if (t[1].b) fuse_file_put(ff);",
        "struct two t; *(int *)&t=1; t.a=0; if (t.a) fuse_file_put(ff);"}) {
    ExpectShown(
        absl::StrCat("enum { NONE, SOME };"
                     "struct bits { _Bool no:1; _Bool yes:1; };"
                     "union either { int a; int b; };"
                     "struct two { short a; short b; };"
                     "void more(struct fuse_file *ff) {",
                     never, "}"));
  }
  for (std::string_view maybe :
       {"int n = 0; n += ask(); if (n) fuse_file_put(ff);",
        "int n = 0; n++; if (n) fuse_file_put(ff);",
        "union some n; n.all = 0; n.bit = ask(); if (n.all) fuse_file_put(ff);",
        "int n; n = ask() & 3; if (n) fuse_file_put(ff);",
        "int n = ask() ? ask() * 2 : 0; if (n) fuse_file_put(ff);",
        "static int n; if (n) fuse_file_put(ff);",
        "if (known) fuse_file_put(ff);", "if (sizes[1]) fuse_file_put(ff);",
        "if (other == ff) fuse_file_put(ff);",
        "int all[2] = {0}; all[ask()] = 1; if (all[1]) fuse_file_put(ff);",
        "int n[2] = {0}; *(n + ask()) = 1; if (n[1]) fuse_file_put(ff);",
        "if (either.a) fuse_file_put(ff);",
        // A store of another size, over what was stored or zeroed.
        "struct two t={0}; *(unsigned *)&t=1; if (t.b) fuse_file_put(ff);",
        "struct two t={0}; t=*(struct two *)other; if (t.b) fuse_file_put(ff);",
        "unsigned n=0; ((struct two *)&n)->b=1; if (n) fuse_file_put(ff);",
        "struct two t={1, 2}; if (*(unsigned *)&t == 1) fuse_file_put(ff);"}) {
    ExpectRefused(Additions{
        {absl::StrCat("extern int known;"
                      "static const int sizes[2] = {1, 1};"
                      "static const union { int a; } either = {1};"
                      "union some { int all; _Bool bit:1; };"
                      "struct two { short a; short b; };"
                      "void more(struct fuse_file *ff, void *other) {",
                      maybe, "}"),
         "was not taken for it"}});
  }
}

TEST(ReferencesTest, WhereMemoryGoesItsReferencesGo) {
  constexpr std::string_view kList =
      "struct list { struct fuse_io_args *ia; };"
      "void more(struct list *list, struct fuse_file *ff) {"
      "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);"
      "  if (!ia) return;"
      "  ia->args.end = fuse_read_end;"
      "  ia->ff = ff;";
  ExpectShown(absl::StrCat(kList, "fuse_file_get(ff); list->ia = ia; }"));
  ExpectRefused(Additions{
      {absl::StrCat(kList, "list->ia = ia; fuse_file_get(ff); }"),
       "in fuse_io_args.ff with no reference taken"},
      // A cleanup function is a call like others.
      {absl::StrCat("void done(int *n);", kList,
                    "{ int n __attribute__((cleanup(done))) = 0; }"
                    "fuse_file_get(ff); }"),
       "in fuse_io_args.ff with no reference taken"},
  });
  // The address of a variable that is no more is some address.
  ExpectShown(
      "struct has { void *data; struct fuse_file *ff; };"
      "static void puts(struct has *has) {"
      "  int n = 0;"
      "  has->data = &n;"
      "  fuse_file_put(has->ff);"
      "}"
      "void more(struct fuse_file *ff) {"
      "  struct has has = {.ff = fuse_file_get(ff)};"
      "  puts(&has);"
      "  if (!has.data) fuse_file_put(ff);"
      "}");
}

TEST(ReferencesTest, AFunctionThatIsGivenAwayIsCalledByAnybody) {
  constexpr std::string_view kNotTaken = "was not taken for it";
  ExpectRefused(Additions{
      {"void *more(void) { return fuse_file_put; }", kNotTaken},
      {"void *more(void) { return fuse_file_put ?: (void *)0; }", kNotTaken},
      {"unsigned more(void) { return (unsigned long)fuse_file_put | 1; }",
       kNotTaken},
      {"struct calls { int : 3; void (*put)(struct fuse_file *); };"
       "static const struct calls calls = {.put = &fuse_file_put};"
       "void more(struct fuse_file *ff) { calls.put(ff); }",
       kNotTaken},
      {"struct calls { int : 3; void (*put)(struct fuse_file *); };"
       "static struct calls calls = {.put = fuse_file_put};"
       "const void *more(void) { return &calls; }",
       kNotTaken},
  });
}

// What the outer unit does is followed too, as it calls what is given to it.
TEST(ReferencesTest, WhoCallsBackIsFollowed) {
  for (std::string_view twice :
       {"int iomap_writepages(struct wpc *wpc) {"
        "  wpc->ops->submit(wpc, wpc->ops->range(wpc));"
        "  return wpc->ops->submit(wpc, 0);"
        "}",
        "int iomap_writepages(struct wpc *wpc) {"
        "  while (ask()) wpc->ops->submit(wpc, wpc->ops->range(wpc));"
        "  return 0;"
        "}"}) {
    EXPECT_THAT(Follow(kFile, twice).refused,
                Contains(HasSubstr("was not taken for it")))
        << twice;
  }
  EXPECT_THAT(Follow(kFile, "").refused,
              Contains(HasSubstr("to iomap_writepages, whose source is not "
                                 "here")));
  ExpectRefused(Additions{
      {"void more(void (*call)(void *), struct fuse_file *ff) {"
       "  struct fill data = {};"
       "  data.ff = fuse_file_get(ff);"
       "  call(&data);"
       "}",
       "to a function that is not known"},
      {"struct has { void *data; };"
       "void more(struct has *has, struct fuse_file *ff) {"
       "  struct fill data = {};"
       "  data.ff = fuse_file_get(ff);"
       "  has->data = &data;"
       "}",
       "stores the address of a variable with a reference away"},
      {"extern void *all[9];"
       "void more(int n, struct fuse_file *ff) {"
       "  struct fill data = {};"
       "  data.ff = fuse_file_get(ff);"
       "  all[n] = &data;"
       "}",
       "stores what leads to a reference away"},
      {"void more(struct fuse_file *ff) {"
       "  struct fill data = {};"
       "  data.ff = fuse_file_get(ff);"
       "  struct fill other = data;"
       "}",
       "copies a struct with a reference in it"},
      {"void more(struct fuse_file *ff) {"
       "  struct fill data = {};"
       "  data.ff = fuse_file_get(ff);"
       "  asm volatile(\"\" : : \"r\"(&data));"
       "}",
       "gives a reference to assembly"},
  });
}

TEST(ReferencesTest, AFunctionWithTooManyPathsIsRefused) {
  constexpr int kFewSteps = 20;
  EXPECT_THAT(Follow(kFile, kIomap, kTypes, kFewSteps).refused,
              Contains(HasSubstr("it has too many paths")));
}

TEST(ReferencesTest, AFunctionWithoutARowIsNotKnown) {
  EXPECT_THAT(Follow(kFile, kIomap, kTypes, kMaxSteps, "x86_64-linux-gnu",
                     std::span<const KernelFunction>())
                  .refused,
              Contains("fs/fuse/file.c:fuse_file_alloc: it stores in "
                       "fuse_file.args without the reference that the object "
                       "was made with"));
}

TEST(ReferencesTest, AnObjectWithNothingToSendIsNotFollowed) {
  EXPECT_THAT(Follow("", "",
                     With(kTypes, "struct fuse_release_args *args; refcount_t",
                          "refcount_t"))
                  .refused,
              ElementsAre("it has no pointer to what is sent"));
  EXPECT_THAT(Follow("", "",
                     With(kTypes, "struct fuse_release_args *args; refcount_t",
                          "struct fuse_release_args *args, *more; refcount_t"))
                  .refused,
              ElementsAre("it has two objects to send"));
}

// The former premise of references.h ("the address of one field is not used to
// get at another, but by container_of, whose struct is there; and neither the
// object nor a file is copied by its bytes through a void *, which private_data
// is") is derived by the refuse-by-default syntax gate.
// No proof: what Clang makes of C has no model to prove against. None tried.
TEST(ReferencesTest, FieldAddressesAndVoidCopiesAreRefused) {
  for (const auto &[bad, refused] :
       std::vector<std::pair<std::string_view, std::vector<std::string>>>{
           // Address of one field of fuse_file cast/offset to reach another.
           {"void more(struct fuse_file *ff) {"
            "  *(struct fuse_release_args **)((char *)&ff->id + 8) = 0;"
            "}",
            {"fs/fuse/file.c:more: casts address of member fuse_file.id:166"}},
           // Address of one field of struct file cast/offset to reach another.
           {"void more(struct file *file, struct fuse_file *ff) {"
            "  *(void **)((char *)&file->flags + 8) = ff;"
            "}",
            {"fs/fuse/file.c:more: casts address of member file.flags:166"}},
           // Address of one field of a holder cast/offset to reach another.
           {"void more(struct fuse_io_args *ia, struct fuse_file *ff) {"
            "  *(struct fuse_file **)((char *)&ia->args + 16) = ff;"
            "}",
            {"fs/fuse/file.c:more: disallowed pointer cast on tracked type:166"}},
           // 210-4a: a nested field's address reaches the pointer to the file.
           {"void more(struct fuse_io_args *ia) {"
            "  *(void **)((char *)&ia->args.opcode + 16) = 0;"
            "}",
            {"fs/fuse/file.c:more: casts address of member fuse_io_args.args:166 "
             "ia->args.opcode"}},
           // Bogus container_of offset (not the field's real offset).
           {"void more(struct fuse_args *args) {"
            "  struct fuse_io_args *ia = (void *)((char *)args - 8);"
            "  if (ia) send(&ia->args);"
            "}",
            {"fs/fuse/file.c:more: unverified void * cast to tracked type:166 "
             "(void *)((char *)args - 8)"}},
           // Object copied by bytes through a void * local.
           {"void more(struct fuse_file *ff, void *dst) {"
            "  void *p = ff;"
            "  __builtin_memcpy(dst, p, sizeof(*ff));"
            "}",
            {"fs/fuse/file.c:more: disallowed cast of tracked type to void "
             "*:166"}},
           // File copied by bytes through a void * local.
           {"void more(struct file *file, void *dst) {"
            "  void *p = file;"
            "  __builtin_memcpy(dst, p, sizeof(*file));"
            "}",
            {"fs/fuse/file.c:more: disallowed cast of tracked type to void "
             "*:166"}},
           // Object copied by bytes directly through file->private_data void *.
           {"void more(struct file *file, void *dst) {"
            "  __builtin_memcpy(dst, file->private_data, 16);"
            "}",
            {"fs/fuse/file.c:more: raw void * use of opaque slot "
             "file.private_data:166"}},
           // file->private_data smuggled into a void * local.
           {"void more(struct file *file, void *dst) {"
            "  void *p = file->private_data;"
            "  __builtin_memcpy(dst, p, 16);"
            "}",
            {"fs/fuse/file.c:more: raw void * use of opaque slot "
             "file.private_data:166"}},
           // Multi-hop pointer chain to fuse_file cast to void *.
           {"struct outer { struct fuse_io_args *ia; };"
            "void more(struct outer *o, void *dst) {"
            "  void *p = o;"
            "  __builtin_memcpy(dst, p, sizeof(*o));"
            "}",
            {"fs/fuse/file.c:more: disallowed cast of tracked type to void "
             "*:166"}},
           // Tracked pointer stored into unlisted void * field and handed off.
           {"struct stash { void *p; };"
            "void hand_off(void *p);"
            "void more(struct stash *s, struct fuse_file *ff) {"
            "  s->p = ff;"
            "  hand_off(s->p);"
            "}",
            {"fs/fuse/file.c:more: disallowed cast of tracked type to void "
             "*:166",
             "fs/fuse/file.c:more: unverified tracked store into void * slot "
             "stash.p"}},
       }) {
    EXPECT_THAT(Follow(absl::StrCat(kFile, bad)).refused,
                ElementsAreArray(refused))
        << bad;
  }
  // Caller-unit opaque slot discovery skips static/uncalled/non-iomap
  // functions and non-record / forward-declared parameters.
  EXPECT_THAT(
      Follow(absl::StrCat(kFile,
                          "struct fwd_only;"
                          "void iomap_aux(int x, struct fwd_only *p);"
                          "void other_call(void);"
                          "void call_aux(void) { iomap_aux(0, 0); other_call(); }"),
             absl::StrCat(
                 kIomap,
                 "struct fwd_only;"
                 "static void iomap_static(struct wpc *w) { (void)w; }"
                 "void iomap_uncalled(struct wpc *w) { (void)w; }"
                 "void iomap_aux(int x, struct fwd_only *p) { (void)x; (void)p; }\n"
                 "# 1 \"/src/fs/other.c\"\n"
                 "void other_call(void) {}\n"))
          .refused,
      IsEmpty());
}

// fs/iomap may not do more with what it is given in a void * than give it back.
TEST(ReferencesTest, FsIomapOnlyGivesBack) {
  // 210-2a: it hands on an object that it was to give back.
  EXPECT_THAT(
      Follow(absl::StrCat(kFile, R"(
        struct iomap_read_folio_ctx { void *read_ctx; };
        void iomap_readahead(struct iomap_read_folio_ctx *ctx);
        void leak_via_read_ctx(struct iomap_read_folio_ctx *ctx,
                               struct fuse_file *ff) {
          ctx->read_ctx = ff;
          iomap_readahead(ctx);
        }
      )"),
             absl::StrCat(kIomap, R"(
        struct iomap_read_folio_ctx { void *read_ctx; };
        void hand_off(void *p);
        void iomap_readahead(struct iomap_read_folio_ctx *ctx) {
          hand_off(ctx->read_ctx);
        }
      )"))
          .refused,
      Contains(HasSubstr("iomap_readahead: does more with "
                         "iomap_read_folio_ctx.read_ctx than give it back")));
  // 210-2b: it copies one object over another, which is put twice then.
  constexpr std::string_view kBoxes = R"(
        struct fuse_r_data { struct fuse_file *ff; };
        struct outer_box { struct fuse_r_data *d; };
        struct iomap_read_folio_ctx {
          const struct fuse_r_ops *ops;
          void *read_ctx;
          void *scratch;
        };
        struct fuse_r_ops { void (*submit)(struct iomap_read_folio_ctx *); };
        void iomap_readahead(struct iomap_read_folio_ctx *ctx);
  )";
  EXPECT_THAT(
      Follow(absl::StrCat(kFile, kBoxes, R"(
        static void fuse_r_submit(struct iomap_read_folio_ctx *ctx) {
          struct outer_box *o = ctx->read_ctx;
          if (o->d && o->d->ff) fuse_file_put(o->d->ff);
          kfree(o->d);
          kfree(o);
        }
        static const struct fuse_r_ops fuse_r_ops = { .submit = fuse_r_submit };
        void read_via_readahead(struct file *file) {
          struct fuse_file *ff = file->private_data;
          struct fuse_r_data *d1 = kzalloc_noprof(sizeof(*d1), 0);
          struct fuse_r_data *d2 = kzalloc_noprof(sizeof(*d2), 0);
          struct outer_box *o1 = kzalloc_noprof(sizeof(*o1), 0);
          struct outer_box *o2 = kzalloc_noprof(sizeof(*o2), 0);
          if (!d1 || !d2 || !o1 || !o2) return;
          d1->ff = fuse_file_get(ff);
          o1->d = d1;
          o2->d = d2;
          struct iomap_read_folio_ctx ctx = {
            .ops = &fuse_r_ops, .read_ctx = o1, .scratch = o2
          };
          iomap_readahead(&ctx);
        }
      )"),
             absl::StrCat(kIomap, kBoxes, R"(
        void iomap_readahead(struct iomap_read_folio_ctx *ctx) {
          struct outer_box *o1 = ctx->read_ctx;
          struct outer_box *o2 = ctx->scratch;
          *o2->d = *o1->d;
          ctx->ops->submit(ctx);
          ctx->ops->submit(ctx);
        }
      )"))
          .refused,
      AllOf(Contains(HasSubstr("iomap_readahead: does more with "
                               "iomap_read_folio_ctx.read_ctx than")),
            Contains(HasSubstr("iomap_readahead: does more with "
                               "iomap_read_folio_ctx.scratch than"))));
}

// What fs/fuse gives a function of fs/iomap that it calls itself is only known
// to come back where that says so in a list, wherever it is declared.
TEST(ReferencesTest, FsIomapMayNotGiveTheOneForTheOther) {
  constexpr std::string_view kSwaps = R"(
        void put(struct pair *t, void *p, void *q) { t->a = q; t->b = p; }
  )";
  constexpr std::string_view kGives = R"(
        void give(struct pair *t, struct fuse_file *ff, struct file *file) {
          t->a = ff;
          t->b = file;
          put(t, ff, file);
        }
  )";
  auto refused = [&](std::string_view header) {
    std::string declared = absl::StrCat(
        "\n# 1 \"/src/", header, "\"\n",
        "struct pair { void *a; void *b; };\n"
        "void put(struct pair *t, void *p, void *q);\n");
    return Follow(absl::StrCat(kFile, declared,
                               "# 1 \"/src/fs/fuse/file.c\"\n", kGives),
                  absl::StrCat(kIomap, declared,
                               "# 1 \"/src/fs/iomap/buffered-io.c\"\n",
                               kSwaps),
                  kTypes)
        .refused;
  };
  EXPECT_THAT(refused("include/linux/iomap.h"),
              ElementsAre("fs/fuse/file.c:give: gives put a void * that is "
                          "not followed:175"));
  EXPECT_THAT(refused("include/linux/other.h"),
              ElementsAre("fs/fuse/file.c:give: gives put a void * that is "
                          "not followed:175"));
}

struct ReferencesNear {
  std::string_view name;
  std::string_view file;        // after kFile
  std::string_view iomap = {};  // after kIomap
};

void PrintTo(const ReferencesNear &n, std::ostream *absl_nonnull os) {
  *os << n.name;
}

class ReferencesNearTest : public ::testing::TestWithParam<ReferencesNear> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(ReferencesNearTest, KernelFormStaysAccepted) {
  const ReferencesNear &n = GetParam();
  References shown = Follow(absl::StrCat(kFile, n.file),
                            absl::StrCat(kIomap, n.iomap));
  EXPECT_THAT(shown.held_in, ElementsAre("fuse_io_args.ff"));
  EXPECT_THAT(shown.refused, IsEmpty());
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Cases, ReferencesNearTest,
    ::testing::Values(
        // Near 210-2a: iomap_readahead of a ctx whose read_ctx holds an
        // untracked pointer, the kernel's real form of that handoff, must
        // stay accepted.
        ReferencesNear{"UntrackedReadCtxHandoff",
                       R"(
        struct untracked_box { int n; };
        struct iomap_read_folio_ctx { void *read_ctx; };
        void iomap_readahead(struct iomap_read_folio_ctx *ctx);
        void near_2a_untracked_read_ctx(struct iomap_read_folio_ctx *ctx,
                                        struct untracked_box *b) {
          ctx->read_ctx = b;
          iomap_readahead(ctx);
        }
      )",
                       R"(
        struct iomap_read_folio_ctx { void *read_ctx; };
        void hand_off(void *p);
        void iomap_readahead(struct iomap_read_folio_ctx *ctx) {
          hand_off(ctx->read_ctx);
        }
      )"},
        // iomap_file_buffered_write fills iomap_iter.private with the file it
        // is given, which fuse_iomap_read_folio_range reads.
        ReferencesNear{"FileThroughIomapIter",
                       R"(
        struct inode_like { int n; };
        struct iomap_iter { struct inode_like *inode; void *private; int n; };
        long iomap_write(struct inode_like *inode, void *private, int n);
        int near_read_range(const struct iomap_iter *iter) {
          struct file *file = iter->private;
          return file != 0;
        }
        long near_write(struct inode_like *inode, struct file *file) {
          return iomap_write(inode, file, 0);
        }
      )",
                       R"(
        struct inode_like { int n; };
        struct iomap_iter { struct inode_like *inode; void *private; int n; };
        int next(struct iomap_iter *iter, int *steps);
        long iomap_write(struct inode_like *inode, void *private, int n) {
          int steps[2] = { 1, 2 };
          struct iomap_iter iter = { .inode = inode, .private = private,
                                     .n = 1 };
          while (next(&iter, steps)) n++;
          return n;
        }
      )"},
        // Near 210-4a: reading a nested untracked field of fuse_io_args
        // stays accepted.
        ReferencesNear{"NestedOpcodeRead",
                       R"(
        int near_4a_nested_opcode_read(struct fuse_io_args *ia) {
          return ia->args.opcode;
        }
      )"},
        // Near 210-2b: the kernel's iomap_writepages callback path stays
        // accepted.
        ReferencesNear{"KernelIomapWritepages", ""}),
    [](const ::testing::TestParamInfo<ReferencesNear> &param) {
      return std::string(param.param.name);
    });

}  // namespace
}  // namespace dcfs

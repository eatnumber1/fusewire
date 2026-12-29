// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which locks the rest of the kernel has when it calls fs/fuse
// (caller_locks.h), of a small fs/namei.c with the shapes of the kernels' own.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
#include "kernel/extract/caller_locks.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/VirtualFileSystem.h"

namespace dcfs {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

// Of the rest of the kernel.
constexpr std::string_view kHeader = R"(
typedef unsigned long u64;
struct mutex { int owner; };
struct rw_semaphore { int count; };
struct inode; struct dentry; struct file; struct folio; struct fs_context;
struct inode_operations {
  int (*unlink)(struct inode *dir, struct dentry *entry);
  int (*rename)(struct inode *from, struct inode *to);
  int (*rmdir)(struct inode *dir, struct dentry *entry);
  int (*tmpfile)(struct inode *dir);
};
struct file_operations { int (*fsync)(struct file *file); };
struct address_space_operations {
  int (*read_folio)(struct file *file, struct folio *folio);
};
struct super_block {
  struct rw_semaphore s_umount;
  struct mutex s_vfs_rename_mutex;
  struct super_block *s_next;
};
struct file_system_type { void (*kill_sb)(struct super_block *sb); };
struct fs_context_operations { int (*get_tree)(struct fs_context *fsc); };
struct address_space {
  struct inode *host;
  const struct address_space_operations *a_ops;
};
struct inode {
  struct rw_semaphore i_rwsem;
  struct address_space *i_mapping;
  const struct inode_operations *i_op;
  unsigned flags;
};
struct dentry {
  struct inode *d_inode;
  struct dentry *d_parent;
  struct super_block *d_sb;
};
struct file {
  struct inode *f_inode;
  const struct file_operations *f_op;
};
struct folio { u64 flags; };
struct fs_context {
  const struct fs_context_operations *ops;
  struct dentry *root;
  struct file_system_type *fs_type;
};
struct path { struct dentry *dentry; struct dentry *mnt; };

_Bool IS_ERR(const void *p);
struct folio *folio_of(int n);
long PTR_ERR(const void *p);
void *ERR_PTR(long error);
int fails(void);
void look(const void *p);
void change(void *p);
struct dentry *d_find(struct inode *dir);
struct file *get_file(struct file *file);
struct file *fget(int fd);
void inode_lock(struct inode *inode);
void inode_lock_shared(struct inode *inode);
_Bool inode_trylock(struct inode *inode);
void inode_unlock(struct inode *inode);
void inode_unlock_shared(struct inode *inode);
void folio_lock(struct folio *folio);
void folio_unlock(struct folio *folio);
void mutex_lock(struct mutex *lock);
void mutex_unlock(struct mutex *lock);
void down_read(struct rw_semaphore *sem);
void up_read(struct rw_semaphore *sem);
void down_write(struct rw_semaphore *sem);
void up_write(struct rw_semaphore *sem);
void downgrade_write(struct rw_semaphore *sem);
struct folio *__filemap_get_folio(struct address_space *mapping, u64 index,
                                  int flags, int gfp);
)";

// fs/fuse.
constexpr std::string_view kFuse = R"(
static int fuse_unlink(struct inode *dir, struct dentry *entry) { return 0; }
static int fuse_rename(struct inode *from, struct inode *to) { return 0; }
static int fuse_tmpfile(struct inode *dir) { return 0; }
static const struct inode_operations fuse_dir_inode_operations = {
  .unlink = fuse_unlink, .rename = fuse_rename, .tmpfile = fuse_tmpfile,
};
static int fuse_fsync(struct file *file) { return 0; }
static const struct file_operations fuse_file_operations = {
  .fsync = fuse_fsync,
};
static const struct file_operations fuse_dir_operations = { };
static int fuse_read_folio(struct file *file, struct folio *folio) {
  return 0;
}
static const struct address_space_operations fuse_file_aops = {
  .read_folio = fuse_read_folio,
};
static void fuse_kill_sb(struct super_block *sb) { }
static struct file_system_type fuse_fs_type = { .kill_sb = fuse_kill_sb };
static int fuse_get_tree(struct fs_context *fsc) { return 0; }
static const struct fs_context_operations fuse_context_ops = {
  .get_tree = fuse_get_tree,
};
struct other_operations { int (*nothing)(void); };
static int other(void);
static const struct other_operations others = { .nothing = other };
static const int number = 1;
)";

absl::StatusOr<std::unique_ptr<clang::ASTUnit>> Parsed(std::string_view text,
                                                       std::string_view file) {
  auto files = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
  files->addFile("/include/linux/fs.h", /*ModificationTime=*/0,
                 llvm::MemoryBuffer::getMemBufferCopy(kHeader));
  return ParseUnit(absl::StrCat("#include <linux/fs.h>\n", text),
                   {"-std=gnu11"}, file, files);
}

// The rows where the rest of the kernel has `code`, without what each begins
// with.
std::vector<std::string> RowsOf(std::string_view code) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> fuse =
      Parsed(kFuse, "fs/fuse/dir.c");
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> caller =
      Parsed(code, "fs/namei.c");
  if (!fuse.ok() || !caller.ok()) {
    return {fuse.status().ToString(), caller.status().ToString()};
  }
  std::vector<clang::ASTContext *> units = {&(*fuse)->getASTContext()};
  std::vector<clang::ASTContext *> callers = {&(*caller)->getASTContext()};
  std::vector<std::string> rows = CallerLockRows("k", units, callers, "");
  for (std::string &row : rows) {
    row = absl::StrReplaceAll(row, {{"k locks fs/fuse/dir.c:", ""},
                                    {" | is called | holds ", ": "},
                                    {"k fs/namei.c:", ""}});
  }
  return rows;
}

TEST(CallerLocks, NamedByWhatItIsGiven) {
  EXPECT_THAT(RowsOf(R"(
static int vfs_unlink(struct inode *dir, struct dentry *dentry) {
  struct inode *target = dentry->d_inode;
  inode_lock(target);
  int err = dir->i_op->unlink(dir, dentry);
  inode_unlock(target);
  return err;
}
long sys_unlink(struct inode *parent) {
  inode_lock(parent);
  vfs_unlink(parent, d_find(parent));
  inode_unlock(parent);
  return 0;
}
long sys_unlinkat(struct dentry *entry, struct inode *other) {
  inode_lock_shared(other);
  other->i_op->unlink(entry->d_inode, entry);
  inode_unlock_shared(other);
  return 0;
}
)"),
              ElementsAre("fuse_unlink: inode.i_rwsem of dir and "
                          "inode.i_rwsem of entry->d_inode",
                          "fuse_unlink: shared inode.i_rwsem"));
}

// What a super block's dentries lead to, whichever of them is asked; and what a
// path keeps in a variable of its own.
TEST(CallerLocks, NamedByWhereItWasLoadedFrom) {
  EXPECT_THAT(RowsOf(R"(
static void lock_parent(struct path *path, struct path *out) {
  *out = *path;
  inode_lock(out->dentry->d_parent->d_inode);
}
long sys_rename(struct path *old) {
  struct path path;
  lock_parent(old, &path);
  struct inode *dir = path.dentry->d_parent->d_inode;
  mutex_lock(&path.dentry->d_parent->d_sb->s_vfs_rename_mutex);
  dir->i_op->rename(dir, path.dentry->d_inode);
  mutex_unlock(&path.dentry->d_sb->s_vfs_rename_mutex);
  inode_unlock(dir);
  return 0;
}
)"),
              ElementsAre("fuse_rename: inode.i_rwsem of from and "
                          "super_block.s_vfs_rename_mutex"));
}

// Whoever calls what is no system call may have more, also where one comes
// there with the same. A lock that is only let go of is one that it was given.
TEST(CallerLocks, OfWhoeverCallsIt) {
  constexpr std::string_view code = R"(
int vfs_fsync(struct file *file) { return file->f_op->fsync(file); }
void vfs_unlock(struct inode *dir) {
  dir->i_op->rename(dir, dir);
  inode_unlock(dir);
}
)";
  EXPECT_THAT(RowsOf(code),
              ElementsAre("fuse_fsync: what calls vfs_fsync holds",
                          "fuse_rename: inode.i_rwsem of from and "
                          "what calls vfs_unlock holds"));
  EXPECT_THAT(RowsOf(absl::StrCat(code, R"(
long sys_fsync(struct file *file) { return file->f_op->fsync(file); }
)")),
              ElementsAre("fuse_fsync: nothing",
                          "fuse_fsync: what calls vfs_fsync holds",
                          "fuse_rename: inode.i_rwsem of from and "
                          "what calls vfs_unlock holds"));
}

// An operation that no table of fs/fuse has is not there, and one that each has
// is.
TEST(CallerLocks, WhetherThereIsAnOperation) {
  EXPECT_THAT(RowsOf(R"(
long sys_unlink(struct inode *dir, struct file *file) {
  if (dir->i_op->rmdir) dir->i_op->unlink(dir, 0);
  inode_lock(dir);
  if (!dir->i_op->rename) dir->i_op->unlink(dir, 0);
  if (!file->f_op->fsync) dir->i_op->rename(dir, dir);
  inode_unlock(dir);
  return 0;
}
)"),
              ElementsAre("fuse_rename: inode.i_rwsem of from"));
  // No path goes on from a lock of nothing, and what is asked of a table that
  // fs/fuse has none of says nothing.
  EXPECT_THAT(RowsOf(R"(
struct other { int (*call)(void); };
long sys_unlink(struct inode *dir, struct inode *to, struct other *other) {
  if (dir->flags) to = 0;
  inode_lock(to);
  other->call();
  to->i_op->unlink(to, 0);
  inode_unlock(to);
  return 0;
}
)"),
              ElementsAre("fuse_unlink: inode.i_rwsem of dir"));
}

TEST(CallerLocks, CalledThroughAVariable) {
  EXPECT_THAT(
      RowsOf(R"(
static int one(struct inode *dir) { return dir->i_op->unlink(dir, 0); }
static int none(struct inode *dir) { return 0; }
static int with(struct inode *dir, int (*call)(struct inode *)) {
  inode_lock(dir);
  int err = call(dir);
  inode_unlock(dir);
  return err;
}
long sys_unlink(struct inode *dir) {
  int (*rename)(struct inode *, struct inode *) = dir->i_op->rename;
  int (*other)(struct inode *) = dir->flags ? none : 0;
  if (other) other(dir);
  rename(dir, dir);
  return with(dir, one);
}
)"),
      ElementsAre("fuse_rename: nothing", "fuse_unlink: inode.i_rwsem of dir",
                  "fuse_unlink: what calls one holds"));
}

// What an operation does with a lock that it is called with.
TEST(CallerLocks, OperationsThatLock) {
  EXPECT_THAT(
      RowsOf(R"(
long sys_umount(struct super_block *sb, struct file_system_type *type) {
  down_write(&sb->s_umount);
  type->kill_sb(sb);
  down_write(&sb->s_umount);
  up_write(&sb->s_umount);
  return 0;
}
long sys_mount(struct fs_context *fsc, struct file *file) {
  int err = fsc->ops->get_tree(fsc);
  if (err) return err;
  file->f_op->fsync(file);
  downgrade_write(&fsc->root->d_sb->s_umount);
  file->f_op->fsync(file);
  up_read(&fsc->root->d_sb->s_umount);
  return 0;
}
typedef int filler_t(struct file *, struct folio *);
static int read_it(struct file *file, struct folio *folio, filler_t *fill) {
  folio_lock(folio);
  int err = fill(file, folio);
  file->f_op->fsync(file);
  return err;
}
long sys_read(struct file *file, struct folio *folio,
              struct address_space *mapping) {
  return read_it(file, folio, mapping->a_ops->read_folio);
}
)"),
      ElementsAre("fuse_fsync: nothing",
                  "fuse_fsync: shared super_block.s_umount",
                  "fuse_fsync: super_block.s_umount", "fuse_get_tree: nothing",
                  "fuse_kill_sb: super_block.s_umount of sb",
                  "fuse_read_folio: folio.flags of folio"));
}

// A guard that fs/ makes for itself, as that of a super block's s_umount.
TEST(CallerLocks, OfAGuard) {
  EXPECT_THAT(RowsOf(R"(
typedef struct { struct super_block *lock; } class_super_t;
static inline class_super_t class_super_constructor(struct super_block *sb) {
  class_super_t made = { .lock = sb }, *to = &made;
  down_read(&to->lock->s_umount);
  return made;
}
static inline void class_super_destructor(class_super_t *to) {
  if (to->lock) up_read(&to->lock->s_umount);
}
long sys_sync(struct file *file, struct super_block *sb) {
  {
    class_super_t guard __attribute__((cleanup(class_super_destructor))) =
        class_super_constructor(sb);
    file->f_op->fsync(file);
  }
  file->f_op->fsync(file);
  return 0;
}
)"),
              ElementsAre("fuse_fsync: nothing",
                          "fuse_fsync: shared super_block.s_umount"));
}

// As lock_rename and vfs_rename: what is asked twice has one answer, and of two
// that are the same the lock of one is that of the other.
TEST(CallerLocks, WhatIsTheSame) {
  EXPECT_THAT(RowsOf(R"(
static void lock_both(struct inode *a, struct inode *b) {
  inode_lock(a);
  if (a != b) inode_lock(b);
}
static void unlock_both(struct inode *a, struct inode *b) {
  inode_unlock(a);
  if (b != a) inode_unlock(b);
}
long sys_rename(struct inode *a, struct inode *b) {
  lock_both(a, b);
  if (a == b) a->i_op->unlink(a, 0);
  if (!(a == b)) a->i_op->rename(a, b);
  unlock_both(a, b);
  return 0;
}
long sys_link(struct inode *a, struct inode *b) {
  if (a != b) return 0;
  inode_lock(a);
  a->i_op->tmpfile(a);
  inode_unlock(b);
  return 0;
}
)"),
              ElementsAre("fuse_rename: inode.i_rwsem of from and "
                          "inode.i_rwsem of to",
                          "fuse_tmpfile: inode.i_rwsem of dir",
                          "fuse_unlink: inode.i_rwsem of dir"));
  // A bit of what a path keeps is what it was.
  EXPECT_THAT(
      RowsOf(R"(
long sys_rename(struct inode *dir) {
  unsigned flags = dir->flags;
  if (flags & 4) inode_lock(dir);
  if (!(flags & 4)) dir->i_op->rename(dir, dir);
  if (flags & 4) inode_unlock(dir);
  return 0;
}
struct work { struct inode *dir; unsigned flags; };
long sys_unlink(struct work *given) {
  struct work work = *given;
  if (work.flags & 4) inode_lock(work.dir);
  if (work.flags & 4) work.dir->i_op->unlink(work.dir, 0);
  if (!(work.flags & 4)) work.dir->i_op->rename(work.dir, work.dir);
  if (work.flags & 4) inode_unlock(work.dir);
  return 0;
}
)"),
      ElementsAre("fuse_rename: nothing", "fuse_unlink: inode.i_rwsem of dir"));
  // Paths that differ only in what they learned go on as one, that knows what
  // all of them know.
  EXPECT_THAT(RowsOf(R"(
static int lock_all(struct inode *dir, struct inode *a, struct inode *b,
                    struct work *work) {
  inode_lock(dir);
  if (dir == a) look(a);
  if (dir == b) change(work);
  return 0;
}
struct work { int n; };
long sys_unlink(struct inode *dir, struct inode *a, struct inode *b) {
  struct work work;
  if (lock_all(dir, a, b, &work)) return 0;
  dir->i_op->unlink(dir, 0);
  if (a == b) look(b);
  inode_unlock(dir);
  return 0;
}
)"),
              ElementsAre("fuse_unlink: inode.i_rwsem of dir"));
}

// As lookup_open: the lock is let go of by the flags, which are less by then.
TEST(CallerLocks, OfBitsThatAreTakenAwayAndAdded) {
  EXPECT_THAT(RowsOf(R"(
struct open_flags { int flags; int mode; };
static struct dentry *lookup_open(struct dentry *dentry, struct file *file,
                                  const struct open_flags *op) {
  struct inode *dir = dentry->d_inode;
  int error, create_error;
  int flags;
retry:
  flags = op->flags;
  create_error = 0;
  if (flags & 64) inode_lock(dir); else inode_lock_shared(dir);
  if (fails()) flags &= ~512;
  if (flags & 64) create_error = fails();
  if (create_error) flags &= ~64;
  if (dir->flags) {
    flags |= 65536;
    if (flags & 65536) dir->i_op->rename(dir, dir);
  } else {
    dir->i_op->unlink(dir, dentry);
  }
  if ((flags & 64) || create_error)
    inode_unlock(dir);
  else
    inode_unlock_shared(dir);
  if (fails()) goto retry;
  return dentry;
}
void make_flags(struct open_flags *op);
long sys_open(struct dentry *dentry, struct file *file) {
  struct open_flags op;
  make_flags(&op);
  lookup_open(dentry, file, &op);
  return 0;
}
)"),
              ElementsAre("fuse_rename: inode.i_rwsem of from",
                          "fuse_rename: shared inode.i_rwsem of from",
                          "fuse_unlink: inode.i_rwsem of dir",
                          "fuse_unlink: shared inode.i_rwsem of dir"));
}

// What a function returns for an error is none where it was read, and is one
// where that is its number.
TEST(CallerLocks, WhatIsNoError) {
  EXPECT_THAT(RowsOf(R"(
static struct file *open_it(int fd, struct inode *dir) {
  struct file *file = fget(fd);
  if (IS_ERR(file)) return ERR_PTR((int)PTR_ERR(file));
  if (file->f_inode != dir) return ERR_PTR(-22);
  inode_lock(dir);
  return get_file(file);
}
long sys_open(int fd, struct inode *dir) {
  struct file *file = open_it(fd, dir);
  if (IS_ERR(file)) return PTR_ERR(file);
  dir->i_op->unlink(dir, 0);
  inode_unlock(dir);
  return 0;
}
)"),
              ElementsAre("fuse_unlink: inode.i_rwsem of dir"));
}

// A folio that a function may have locked, by flags that it is given; one that
// it is not given, it does not unlock.
TEST(CallerLocks, OfFolios) {
  EXPECT_THAT(RowsOf(R"(
static void drop(struct address_space *mapping, int n) {
  struct folio *folio = __filemap_get_folio(mapping, n, 2, 0);
  if (!IS_ERR(folio)) folio_unlock(folio);
}
long sys_read(struct file *file, struct address_space *mapping, int flags) {
  struct folio *folio = __filemap_get_folio(mapping, 0, flags, 0);
  if (IS_ERR(folio)) return 0;
  drop(mapping, 1);
  file->f_op->fsync(file);
  folio_unlock(folio);
  return 0;
}
)"),
              ElementsAre("fuse_fsync: folio.flags", "fuse_fsync: nothing"));
}

// A loop goes on for as long as it likes, with what it counts and what it
// learned forgotten in the end, and the lock not.
TEST(CallerLocks, InALoop) {
  std::string learns;
  constexpr int kLearns = 9;  // 2^9 is more than caller_locks.cc's kForgets
  for (int i = 0; i < kLearns; ++i) {
    absl::StrAppend(&learns, "    if (fails()) had", i, " = 1;\n");
  }
  EXPECT_THAT(RowsOf(absl::StrReplaceAll(R"(
long sys_unlink(struct inode *dir, struct super_block *sb) {
  int n = 0, even = 0;
  int had0 = 0, had1 = 0, had2 = 0, had3 = 0, had4 = 0, had5 = 0, had6 = 0;
  int had7 = 0, had8 = 0;
  struct inode *next = dir;
  inode_lock(dir);
  while (sb) {
    ++n;
    if (fails()) even = n;
    change(&had8);
LEARNS
    look(++next);
    down_read(&sb->s_umount);
    if (n == 1000) dir->i_op->rename(dir, dir);
    up_read(&sb->s_umount);
    sb = sb->s_next;
  }
  dir->i_op->unlink(dir, 0);
  inode_unlock(dir);
  return even;
}
)",
                                         {{"LEARNS", learns}})),
              ElementsAre("fuse_rename: inode.i_rwsem of from and "
                          "shared super_block.s_umount",
                          "fuse_unlink: inode.i_rwsem of dir"));
}

// A variable that a function only reads is as it was; one that it may change,
// or gives to a function that may, is not.
TEST(CallerLocks, WhatACallMayChange) {
  constexpr std::string_view code = R"(
struct work { struct inode *dir; int all; struct mutex mutex; };
static int reads(struct work *work) {
  look(work);
  return work->all + work->mutex.owner;
}
static void with(struct work *work, struct super_block *sb) {
  down_read(&sb->s_umount);
  if (reads(work)) look(work->dir);
  up_read(&sb->s_umount);
}
long sys_unlink(struct inode *dir, struct super_block *sb) {
  struct work work = { .dir = dir };
  inode_lock(work.dir);
  with(&work, sb);
  with(&work, sb);
  change(sb);
  work.dir->i_op->unlink(work.dir, 0);
  inode_unlock(dir);
  return 0;
}
)";
  EXPECT_THAT(RowsOf(code), ElementsAre("fuse_unlink: inode.i_rwsem of dir"));
  EXPECT_THAT(
      RowsOf(absl::StrReplaceAll(code, {{"look(work);", "change(work);"}})),
      ElementsAre("fuse_unlink: inode.i_rwsem"));
}

// A variable that is changed while a lock is held that it led to: what it leads
// to then is another, each time.
TEST(CallerLocks, OfWhatAVariableHadBefore) {
  EXPECT_THAT(RowsOf(R"(
void next(struct path *path);
void print(const char *how, ...);
long sys_unlink(void) {
  struct path path;
  next(&path);
  struct inode *first = path.dentry->d_inode;
  inode_lock(first);
  first->i_op->unlink(first, 0);
  next(&path);
  struct inode *second = path.dentry->d_inode;
  inode_lock(second);
  look(&path);
  next(&path);
  print("%p", &path);
  first->i_op->rename(first, second);
  path.dentry->d_inode->i_op->tmpfile(path.dentry->d_inode);
  inode_unlock(second);
  inode_unlock(first);
  return 0;
}
)"),
              ElementsAre("fuse_rename: inode.i_rwsem of from and "
                          "inode.i_rwsem of to",
                          "fuse_tmpfile: inode.i_rwsem",
                          "fuse_unlink: inode.i_rwsem of dir"));
}

// What no path leads to has a name that is made up. Where a path has one lock
// of a kind, it is that one which is let go of; where it has none, it was given
// it; and where it has two, that is not known.
TEST(CallerLocks, OfWhatNoPathLeadsTo) {
  EXPECT_THAT(
      RowsOf(R"(
static void lock_it(struct dentry *entry) { inode_lock(entry->d_inode); }
static void unlock_it(struct dentry *entry) { inode_unlock(entry->d_inode); }
long sys_unlink(struct inode *dir) {
  lock_it(d_find(dir));
  dir->i_op->unlink(dir, 0);
  unlock_it(d_find(dir));
  return 0;
}
long sys_unlinkat(struct inode *dir) {
  lock_it(d_find(dir));
  inode_unlock(dir);
  dir->i_op->unlink(dir, 0);
  return 0;
}
long sys_rename(struct inode *dir) {
  dir->i_op->rename(dir, dir);
  unlock_it(d_find(dir));
  return 0;
}
long sys_tmpfile(struct inode *dir, struct inode *other) {
  inode_lock(dir);
  inode_lock(other);
  unlock_it(d_find(dir));
  dir->i_op->tmpfile(dir);
  return 0;
}
)"),
      ElementsAre("sys_tmpfile not derived: locks: unlock_it: it lets "
                  "go of `inode.i_rwsem of entry in unlock_it->d_inode`"
                  ", not known which",
                  "fuse_rename: inode.i_rwsem", "fuse_unlink: inode.i_rwsem",
                  "fuse_unlink: nothing"));
}

// Of folios a path may have as many as it likes, and of an inode one: it does
// not get what it has once more.
TEST(CallerLocks, OfMoreThanOne) {
  EXPECT_THAT(RowsOf(R"(
long sys_read(struct file *file, struct address_space *mapping,
              struct inode *dir) {
  struct folio *one = __filemap_get_folio(mapping, 0, 2, 0);
  if (IS_ERR(one)) return 0;
  struct folio *two = __filemap_get_folio(mapping, 1, 2, 0);
  if (__builtin_expect(!IS_ERR(two), 1)) mapping->a_ops->read_folio(file, two);
  return 0;
}
long sys_fsync(struct file *file) {
  for (int n = 0; n < 4; ++n) folio_lock(folio_of(n));
  file->f_op->fsync(file);
  return 0;
}
long sys_unlink(struct inode *dir) {
  inode_lock(dir);
  if (inode_trylock(dir)) dir->i_op->rename(dir, dir);
  dir->i_op->unlink(dir, 0);
  inode_unlock(dir);
  return 0;
}
)"),
              ElementsAre("fuse_fsync: folio.flags",
                          "fuse_read_folio: folio.flags and folio.flags of "
                          "folio",
                          "fuse_unlink: inode.i_rwsem of dir"));
}

// A function that returns a folio returns it locked, or may have unlocked one
// that somebody else has.
TEST(CallerLocks, OfAFolioThatIsReturned) {
  EXPECT_THAT(RowsOf(R"(
static struct folio *get(struct address_space *mapping, struct folio *old) {
  if (old) folio_unlock(old);
  return __filemap_get_folio(mapping, 0, 2, 0);
}
long sys_read(struct file *file, struct address_space *mapping,
              struct folio *old) {
  struct folio *folio = get(mapping, old);
  if (IS_ERR(folio)) return 0;
  file->f_op->fsync(file);
  folio_unlock(folio);
  return 0;
}
)"),
              ElementsAre("fuse_fsync: folio.flags"));
}

// 7.0's thaw of every file system lets go of each super block's lock twice.
TEST(CallerLocks, NotOfTheThawOfAll) {
  EXPECT_THAT(RowsOf(R"(
void do_thaw_all(struct super_block *sb, struct file *file) {
  file->f_op->fsync(file);
}
)"),
              IsEmpty());
}

TEST(CallerLocks, WhatIsNotDerivedSaysWhy) {
  EXPECT_THAT(RowsOf(R"(
long sys_unlink(struct inode *dir) {
  inode_lock(dir);
  inode_lock(dir);
  dir->i_op->unlink(dir, 0);
  return 0;
}
)"),
              ElementsAre("sys_unlink not derived: locks: sys_unlink: it takes "
                          "`inode.i_rwsem of dir` twice",
                          "fuse_unlink: inode.i_rwsem of dir"));
}

}  // namespace
}  // namespace dcfs

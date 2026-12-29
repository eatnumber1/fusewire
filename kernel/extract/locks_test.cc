// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which locks the kernel holds while it waits for the server (locks.h), of a
// small dir.c with the shapes of the kernels' own, and of one change of it at a
// time.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
#include "kernel/extract/locks.h"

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
#include "kernel/extract/opcodes.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/VirtualFileSystem.h"

namespace dcfs {
namespace {

using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;

// Of the rest of the kernel.
constexpr std::string_view kHeader = R"(
typedef unsigned int u32;
typedef unsigned long u64;
typedef struct { int counter; } wait_queue_head_t;
enum fuse_opcode {
  FUSE_LOOKUP = 1, FUSE_READ = 15, FUSE_WRITE = 16, FUSE_RELEASE = 18,
  FUSE_FSYNC = 20, FUSE_FSYNCDIR = 30
};
enum fuse_notify_code { FUSE_NOTIFY_DELETE = 6, FUSE_NOTIFY_STORE = 4 };
struct mutex { int owner; };
struct rw_semaphore { int count; };
struct inode;
struct address_space { struct inode *host; struct rw_semaphore invalidate_lock; };
struct inode { struct rw_semaphore i_rwsem; struct address_space *i_mapping; };
struct dentry { struct inode *d_inode; struct dentry *next; };
struct file { struct inode *f_inode; struct address_space *f_mapping; };
struct folio { u64 flags; };
struct iov_iter { _Bool data_source; };
struct fuse_conn { struct rw_semaphore killsb; int initialized; };
struct fuse_inode { struct inode inode; struct mutex mutex; };
struct fuse_in_arg { unsigned size; const void *value; };
struct fuse_args { u64 nodeid; u32 opcode; struct fuse_in_arg in_args[4]; };
struct fuse_io_args { struct fuse_args args; struct folio *folios[2]; int n; };
struct fuse_req { wait_queue_head_t waitq; struct fuse_args *args; };
struct file_operations {
  int (*fsync)(struct file *);
  long (*write_iter)(struct file *, struct iov_iter *);
  long (*read_iter)(struct file *, struct iov_iter *);
};

_Bool IS_ERR(const void *p);
void look(void *p);
int fails(void);
int uninterruptible(void);
long prepare_to_wait_event(wait_queue_head_t *q);
void wake(wait_queue_head_t *q);
struct inode *ilookup(u64 nodeid);
struct dentry *d_find(struct inode *dir);
void inode_lock(struct inode *inode);
void inode_lock_shared(struct inode *inode);
_Bool inode_trylock(struct inode *inode);
void inode_unlock(struct inode *inode);
void inode_unlock_shared(struct inode *inode);
void filemap_invalidate_lock(struct address_space *mapping);
void filemap_invalidate_unlock(struct address_space *mapping);
void folio_lock(struct folio *folio);
void folio_unlock(struct folio *folio);
void mutex_lock(struct mutex *lock);
int mutex_lock_killable(struct mutex *lock);
void mutex_unlock(struct mutex *lock);
void down_read(struct rw_semaphore *sem);
void up_read(struct rw_semaphore *sem);
void downgrade_write(struct rw_semaphore *sem);
struct dentry *start_removing_dentry(struct dentry *dir, struct dentry *child);
void end_removing(struct dentry *child);
struct folio *__filemap_get_folio(struct address_space *mapping, u64 index,
                                  u32 flags, u32 gfp);
typedef struct { struct mutex *lock; } class_mutex_t;
static inline class_mutex_t class_mutex_constructor(struct mutex *lock) {
  class_mutex_t made = { .lock = lock }, *to = &made;
  mutex_lock(to->lock);
  return made;
}
static inline void class_mutex_destructor(class_mutex_t *to) {
  if (to->lock) mutex_unlock(to->lock);
}
static inline void *class_mutex_lock_ptr(class_mutex_t *to) {
  return to->lock;
}
typedef struct { struct rw_semaphore *lock; } class_rwsem_read_t;
static inline class_rwsem_read_t class_rwsem_read_constructor(
    struct rw_semaphore *lock) {
  class_rwsem_read_t made = { .lock = lock }, *to = &made;
  down_read(to->lock);
  return made;
}
static inline void class_rwsem_read_destructor(class_rwsem_read_t *to) {
  if (to->lock) up_read(to->lock);
}
void kfree(void *at);
static inline void free_it(void **at) { kfree(*at); }
struct dentry_root { int count; };
struct super_block { struct rw_semaphore s_umount; };
struct fs_context { struct dentry_root *root; };
struct super_block *sget_fc(struct fs_context *fsc);
void deactivate_locked_super(struct super_block *sb);
void kill_anon_super(struct super_block *sb);
int get_tree_nodev(struct fs_context *fsc);
struct page { struct folio folio; };
void unlock_page(struct page *page);
int set_page_dirty_lock(struct page *page);
struct page *pagecache_get_page(struct address_space *mapping, u64 index,
                                u32 flags, u32 gfp);
static inline struct page *find_lock_page(struct address_space *mapping,
                                          u64 index) {
  return pagecache_get_page(mapping, index, 2, 0);
}
static inline struct inode *file_inode(const struct file *f) {
  return f->f_inode;
}
static inline struct inode *d_inode(const struct dentry *d) {
  return d->d_inode;
}
static inline struct folio *filemap_grab_folio(struct address_space *mapping,
                                               u64 index) {
  return __filemap_get_folio(mapping, index, 6, 0);
}
static inline struct folio *write_begin(struct file *file) {
  u32 flags = 6;
  look(file);
  return __filemap_get_folio(file->f_mapping, 0, flags, 0);
}
static inline _Bool iov_iter_rw(const struct iov_iter *i) {
  return i->data_source;
}

)";

constexpr std::string_view kSends = R"(
#include </include/linux/fs.h>
static void request_wait_answer(struct fuse_req *req) {
  if (uninterruptible()) return;
  prepare_to_wait_event(&req->waitq);
}
long fuse_simple_request(struct fuse_args *args) {
  struct fuse_req req = { .args = args };
  request_wait_answer(&req);
  return fails();
}
int fuse_simple_background(struct fuse_args *args) {
  struct fuse_req req = { .args = args };
  wake(&req.waitq);
  return fails();
}
)";

absl::StatusOr<std::vector<std::string>> RowsOfText(std::string_view text) {
  auto files = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
  files->addFile("/include/linux/fs.h", /*ModificationTime=*/0,
                 llvm::MemoryBuffer::getMemBufferCopy(kHeader));
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(text, {"-std=gnu11"}, "fs/fuse/dir.c", files);
  if (!unit.ok()) {
    return unit.status();
  }
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  absl::StatusOr<std::vector<Opcode>> opcodes = DeclaredOpcodes("k", contexts);
  if (!opcodes.ok()) {
    return opcodes.status();
  }
  auto request = [](std::string_view of, std::string_view via,
                    std::string_view op) {
    return absl::StrCat("k fs/fuse/dir.c:", of, "#1 derived | via=", via,
                        " | op=", op);
  };
  std::string not_sent =
      absl::StrCat("k fs/fuse/dir.c:fuse_put#2 derived | ",
                   "via=fuse_simple_background | opcode=0[never stored]");
  std::vector<std::string> requests = {
      request("fuse_common", "fuse_simple_request", "20[FUSE_FSYNC]"),
      request("fuse_common", "fuse_simple_request", "30[FUSE_FSYNCDIR]"),
      request("fuse_lookup", "fuse_simple_request", "1[FUSE_LOOKUP]"),
      request("fuse_put", "fuse_simple_background", "18[FUSE_RELEASE]"),
      request("fuse_perform", "fuse_send_write", "16[FUSE_WRITE]"),
      not_sent,
      "k fs/fuse/dir.c:fuse_dev derived | nothing of a request"};
  return LockRows("k", contexts, "", requests, *opcodes);
}

// The rows of `code`, without what each begins with.
std::vector<std::string> RowsOf(std::string_view code) {
  absl::StatusOr<std::vector<std::string>> rows =
      RowsOfText(absl::StrCat(kSends, code));
  if (!rows.ok()) {
    return {rows.status().ToString()};
  }
  for (std::string &row : *rows) {
    row = absl::StrReplaceAll(
        row, {{"k locks fs/fuse/dir.c:", ""}, {"k fs/fuse/dir.c:", ""}});
  }
  return *rows;
}

std::vector<std::string> RowsWith(std::string_view code, std::string_view from,
                                  std::string_view to) {
  std::string changed = absl::StrReplaceAll(code, {{from, to}});
  return changed == code
             ? std::vector{absl::StrCat("nothing is changed: ", from)}
             : RowsOf(changed);
}

// As fuse_fsync and fuse_dir_fsync.
constexpr std::string_view kFsync = R"(
static int fuse_common(struct file *file, int opcode) {
  struct fuse_args args = {};
  args.opcode = opcode;
  return fuse_simple_request(&args);
}
int fuse_fsync(struct file *file) {
  struct inode *inode = file->f_mapping->host;
  int err;
  inode_lock(inode);
  err = fails();
  if (err) goto out;
  err = fuse_common(file, FUSE_FSYNC);
out:
  inode_unlock(inode);
  return err;
}
int fuse_dir_fsync(struct file *file) {
  struct inode *inode = file_inode(file);
  int err;
  inode_lock(inode);
  err = fuse_common(file, FUSE_FSYNCDIR);
  inode_unlock(inode);
  return err;
}
)";

TEST(Locks, HeldWhileARequestWaits) {
  EXPECT_THAT(
      RowsOf(kFsync),
      ElementsAre(
          "fuse_dir_fsync | takes inode.i_rwsem of file->f_inode | "
          "holds nothing",
          "fuse_dir_fsync | waits for FUSE_FSYNCDIR | "
          "holds inode.i_rwsem of file->f_inode",
          "fuse_fsync | takes inode.i_rwsem of file->f_inode | holds nothing",
          "fuse_fsync | waits for FUSE_FSYNC | "
          "holds inode.i_rwsem of file->f_inode"));
}

TEST(Locks, NotHeldOnceLetGoOf) {
  EXPECT_THAT(RowsWith(kFsync, "  err = fuse_common(file, FUSE_FSYNC);",
                       "  inode_unlock(inode); "
                       "return fuse_common(file, FUSE_FSYNC);"),
              Contains("fuse_fsync | waits for FUSE_FSYNC | holds nothing"));
}

TEST(Locks, SharedIsSaid) {
  EXPECT_THAT(RowsWith(kFsync, "lock(inode)", "lock_shared(inode)"),
              Contains("fuse_fsync | waits for FUSE_FSYNC | "
                       "holds shared inode.i_rwsem of file->f_inode"));
}

// As fuse_open of 6.14, whose error leaves the mapping locked.
TEST(Locks, LeftWhenItReturns) {
  EXPECT_THAT(
      RowsOf(R"(
int fuse_lookup(struct inode *inode) {
  struct fuse_args args = {};
  int err;
  inode_lock(inode);
  filemap_invalidate_lock(inode->i_mapping);
  if (fails()) goto unlock;
  args.opcode = FUSE_LOOKUP;
  err = fuse_simple_request(&args);
  filemap_invalidate_unlock(inode->i_mapping);
unlock:
  inode_unlock(inode);
  return err;
}
)"),
      ElementsAre("fuse_lookup | leaves address_space.invalidate_lock of "
                  "inode->i_mapping",
                  "fuse_lookup | takes address_space.invalidate_lock of "
                  "inode->i_mapping | holds inode.i_rwsem of inode",
                  "fuse_lookup | takes inode.i_rwsem of inode | holds nothing",
                  "fuse_lookup | waits for FUSE_LOOKUP | holds "
                  "address_space.invalidate_lock of inode->i_mapping and "
                  "inode.i_rwsem of inode"));
}

// As fuse_lock_inode and its callers: whether it is locked is in a truth.
constexpr std::string_view kMaybe = R"(
static _Bool fuse_lock_inode(struct fuse_inode *fi) {
  _Bool locked = 0;
  if (fails()) {
    mutex_lock(&fi->mutex);
    locked = 1;
  }
  return locked;
}
static void fuse_unlock_inode(struct fuse_inode *fi, _Bool locked) {
  if (locked) mutex_unlock(&fi->mutex);
}
int fuse_lookup(struct fuse_inode *fi) {
  struct fuse_args args = {};
  _Bool locked = fuse_lock_inode(fi);
  args.opcode = FUSE_LOOKUP;
  int err = fuse_simple_request(&args);
  fuse_unlock_inode(fi, locked);
  return err;
}
)";

TEST(Locks, OfSomePathsOnly) {
  EXPECT_THAT(RowsOf(kMaybe),
              ElementsAre("fuse_lookup | takes fuse_inode.mutex of fi | "
                          "holds nothing",
                          "fuse_lookup | waits for FUSE_LOOKUP | "
                          "holds nothing or fuse_inode.mutex of fi"));
}

TEST(Locks, NotHadWhereItFails) {
  EXPECT_THAT(RowsOf(R"(
int fuse_lookup(struct fuse_inode *fi) {
  struct fuse_args args = { .opcode = FUSE_LOOKUP };
  if (mutex_lock_killable(&fi->mutex)) return fuse_simple_request(&args);
  mutex_unlock(&fi->mutex);
  return 0;
}
)"),
              Contains("fuse_lookup | waits for FUSE_LOOKUP | holds nothing"));
}

TEST(Locks, OneThatIsTriedIsNotWaitedFor) {
  EXPECT_THAT(RowsOf(R"(
int fuse_lookup(struct inode *inode) {
  struct fuse_args args = { .opcode = FUSE_LOOKUP };
  int err;
  if (!inode_trylock(inode)) return -11;
  err = fuse_simple_request(&args);
  inode_unlock(inode);
  return err;
}
)"),
              ElementsAre("fuse_lookup | waits for FUSE_LOOKUP | "
                          "holds inode.i_rwsem of inode"));
}

TEST(Locks, OfAVariable) {
  EXPECT_THAT(RowsOf(R"(
static struct mutex fuse_mutex;
int fuse_lookup(struct file *file) {
  mutex_lock(&fuse_mutex);
  mutex_unlock(&fuse_mutex);
  return 0;
}
)"),
              ElementsAre("fuse_lookup | takes fuse_mutex | holds nothing"));
}

// As the notifications: each is a row of its own, and what calls it none.
constexpr std::string_view kNotify = R"(
static int fuse_reverse(struct fuse_conn *fc, u64 nodeid) {
  struct inode *parent = ilookup(nodeid);
  struct dentry *entry = d_find(parent);
  inode_lock(parent);
  inode_lock(d_inode(entry));
  look(entry);
  inode_unlock(d_inode(entry));
  inode_unlock(parent);
  return 0;
}
static int fuse_notify_delete(struct fuse_conn *fc) {
  int err;
  down_read(&fc->killsb);
  err = fuse_reverse(fc, 7);
  up_read(&fc->killsb);
  return err;
}
static int fuse_notify(struct fuse_conn *fc, int code) {
  switch (code) {
    case FUSE_NOTIFY_DELETE:
      return fuse_notify_delete(fc);
    default:
      return -22;
  }
}
long fuse_dev_write(struct fuse_conn *fc) { return fuse_notify(fc, fails()); }
)";

TEST(Locks, OfANotification) {
  EXPECT_THAT(
      RowsOf(kNotify),
      ElementsAre("fuse_notify_delete for FUSE_NOTIFY_DELETE | takes "
                  "inode.i_rwsem of d_inode(entry) in fuse_reverse | holds "
                  "inode.i_rwsem of parent in fuse_reverse and "
                  "shared fuse_conn.killsb of fc",
                  "fuse_notify_delete for FUSE_NOTIFY_DELETE | takes "
                  "inode.i_rwsem of parent in fuse_reverse | holds "
                  "shared fuse_conn.killsb of fc",
                  "fuse_notify_delete for FUSE_NOTIFY_DELETE | takes "
                  "shared fuse_conn.killsb of fc | holds nothing"));
}

// As fuse_dev_splice_write, which lets go of its lock before.
TEST(Locks, ANotificationIsRunWithNone) {
  constexpr std::string_view write =
      "long fuse_dev_write(struct fuse_conn *fc) { "
      "return fuse_notify(fc, fails()); }";
  EXPECT_THAT(RowsWith(kNotify, write, R"(
static struct mutex pipe;
long fuse_dev_write(struct fuse_conn *fc) {
  mutex_lock(&pipe);
  mutex_unlock(&pipe);
  return fuse_notify(fc, fails());
}
)"),
              Contains("fuse_dev_write | takes pipe | holds nothing"));
  EXPECT_THAT(RowsWith(kNotify, write, R"(
static struct mutex pipe;
long fuse_dev_write(struct fuse_conn *fc) {
  mutex_lock(&pipe);
  long err = fuse_notify(fc, fails());
  mutex_unlock(&pipe);
  return err;
}
)"),
              Contains("fuse_dev_write not derived: locks: fuse_notify: it "
                       "runs a notification with a lock held"));
}

// As fuse_reverse_inval_entry of 6.19 and 7.0.
TEST(Locks, OfTheParentOfWhatIsRemoved) {
  EXPECT_THAT(
      RowsOf(R"(
int fuse_lookup(struct dentry *dir, struct dentry *child) {
  struct fuse_args args = { .opcode = FUSE_LOOKUP };
  struct dentry *entry = start_removing_dentry(dir, child);
  int err;
  if (IS_ERR(entry)) return -2;
  err = fuse_simple_request(&args);
  end_removing(entry);
  return err;
}
int fuse_other(struct inode *inode, struct dentry *child) {
  struct dentry *entry = start_removing_dentry(d_find(inode), child);
  if (IS_ERR(entry)) return -2;
  end_removing(entry);
  return 0;
}
)"),
      ElementsAre(
          "fuse_lookup | takes inode.i_rwsem of dir->d_inode | holds nothing",
          "fuse_lookup | waits for FUSE_LOOKUP | "
          "holds inode.i_rwsem of dir->d_inode",
          "fuse_other | takes inode.i_rwsem of d_find(inode)->d_inode in "
          "fuse_other | holds nothing"));
}

// As fuse_file_put: the request was made elsewhere, and the rows of the
// requests know which. Nobody waits for its answer.
TEST(Locks, WhatIsQueuedIsNotWaitedFor) {
  EXPECT_THAT(RowsOf(R"(
void fuse_put(struct inode *inode, struct fuse_args *args) {
  inode_lock(inode);
  fuse_simple_background(args);
  inode_unlock(inode);
}
)"),
              ElementsAre("fuse_put | queues FUSE_RELEASE | "
                          "holds inode.i_rwsem of inode",
                          "fuse_put | takes inode.i_rwsem of inode | "
                          "holds nothing"));
}

// As fuse_perform_write: the folio of a request that waits is locked, and which
// of its folios is unlocked after it is not known.
constexpr std::string_view kWrite = R"(
static long fuse_send_write(struct fuse_io_args *ia) {
  long err;
  look(ia);
  err = fuse_simple_request(&ia->args);
  for (int i = 0; i < ia->n; i++) folio_unlock(ia->folios[i]);
  return err;
}
static long fuse_perform(struct file *file, struct fuse_io_args *ia) {
  struct folio *folio = __filemap_get_folio(file->f_mapping, 0, 6, 0);
  if (IS_ERR(folio)) return -12;
  ia->folios[0] = folio;
  ia->n = 1;
  return fuse_send_write(ia);
}
long fuse_write(struct file *file, struct fuse_io_args *ia) {
  return fuse_perform(file, ia);
}
)";

TEST(Locks, OfAFolioOfTheCache) {
  EXPECT_THAT(RowsOf(kWrite),
              ElementsAre("fuse_write | takes folio.flags of a folio of the "
                          "cache | holds nothing",
                          "fuse_write | waits for FUSE_WRITE | "
                          "holds folio.flags of a folio of the cache"));
  for (std::string_view other :
       {"filemap_grab_folio(file->f_mapping, 0)", "write_begin(file)"}) {
    EXPECT_THAT(
        RowsWith(kWrite, "__filemap_get_folio(file->f_mapping, 0, 6, 0)",
                 other),
        RowsOf(kWrite))
        << other;
  }
  EXPECT_THAT(RowsWith(kWrite, "f_mapping, 0, 6, 0", "f_mapping, 0, 4, 0"),
              ElementsAre("fuse_write | waits for FUSE_WRITE | holds nothing"));
}

// As fuse_add_dirent_to_cache, which is given none where there is none.
TEST(Locks, OfAPageOfTheCache) {
  EXPECT_THAT(RowsOf(R"(
int fuse_lookup(struct file *file) {
  struct fuse_args args = { .opcode = FUSE_LOOKUP };
  struct page *page = find_lock_page(file->f_mapping, 0);
  if (!page) return 0;
  int err = fuse_simple_request(&args);
  unlock_page(page);
  return err;
}
)"),
              ElementsAre("fuse_lookup | takes folio.flags of a folio of the "
                          "cache | holds nothing",
                          "fuse_lookup | waits for FUSE_LOOKUP | "
                          "holds folio.flags of a folio of the cache"));
}

TEST(Locks, TakenAndLetGoOfByOneCall) {
  EXPECT_THAT(RowsOf(R"(
int fuse_lookup(struct page *page, struct inode *inode) {
  struct fuse_args args = { .opcode = FUSE_LOOKUP };
  inode_lock(inode);
  set_page_dirty_lock(page);
  inode_unlock(inode);
  return fuse_simple_request(&args);
}
)"),
              ElementsAre("fuse_lookup | takes folio.flags of page | "
                          "holds inode.i_rwsem of inode",
                          "fuse_lookup | takes inode.i_rwsem of inode | "
                          "holds nothing",
                          "fuse_lookup | waits for FUSE_LOOKUP | "
                          "holds nothing"));
}

// As fuse_get_tree_submount, fuse_get_tree and fuse_kill_sb_anon.
TEST(Locks, OfASuperBlock) {
  EXPECT_THAT(
      RowsOf(R"(
int fuse_submount(struct fs_context *fsc, struct fuse_conn *fc) {
  struct super_block *sb = sget_fc(fsc);
  if (IS_ERR(sb)) return -12;
  if (fails()) {
    deactivate_locked_super(sb);
    return -12;
  }
  down_read(&fc->killsb);
  up_read(&fc->killsb);
  return 0;
}
int fuse_get_tree(struct fs_context *fsc) { return get_tree_nodev(fsc); }
void fuse_kill(struct super_block *sb) {
  struct fuse_args args = { .opcode = FUSE_LOOKUP };
  fuse_simple_request(&args);
  kill_anon_super(sb);
}
)"),
      ElementsAre(
          "fuse_get_tree | leaves super_block.s_umount of fsc->root->d_sb",
          "fuse_get_tree | takes super_block.s_umount of fsc->root->d_sb | "
          "holds nothing",
          "fuse_kill | is given super_block.s_umount of sb",
          "fuse_kill | waits for FUSE_LOOKUP | "
          "holds super_block.s_umount of sb",
          "fuse_submount | leaves super_block.s_umount of a super block of "
          "sget_fc",
          "fuse_submount | takes shared fuse_conn.killsb of fc | "
          "holds super_block.s_umount of a super block of sget_fc",
          "fuse_submount | takes super_block.s_umount of a super block of "
          "sget_fc | holds nothing"));
}

// A function that is called twice, with what makes it take a lock only once,
// or another one: a variable, what one has, and what is known of a pointer.
TEST(Locks, EachCallThatMayDiffer) {
  EXPECT_THAT(RowsOf(R"(
static struct mutex one;
static struct mutex two;
static void with(struct mutex *lock) {
  mutex_lock(lock);
  mutex_unlock(lock);
}
int fuse_lookup(struct inode *inode) {
  with(&one);
  with(&two);
  return 0;
}
)"),
              ElementsAre("fuse_lookup | takes one | holds nothing",
                          "fuse_lookup | takes two | holds nothing"));
  EXPECT_THAT(RowsOf(R"(
struct mode { int async; };
struct modes { struct mode *mode; };
static int deep(struct modes *modes, struct inode *inode) {
  if (modes->mode->async) {
    inode_lock(inode);
    inode_unlock(inode);
  }
  return 0;
}
int fuse_lookup(struct inode *inode) {
  struct mode mode = { .async = 0 };
  struct modes modes = { .mode = &mode };
  deep(&modes, inode);
  mode.async = 1;
  deep(&modes, inode);
  return 0;
}
)"),
              ElementsAre("fuse_lookup | takes inode.i_rwsem of inode | "
                          "holds nothing"));
  EXPECT_THAT(RowsOf(R"(
static void with(struct dentry *entry, struct inode *inode) {
  if (!entry) {
    inode_lock(inode);
    inode_unlock(inode);
  }
}
int fuse_lookup(struct inode *inode) {
  struct dentry *a = d_find(inode);
  struct dentry *b = d_find(inode);
  if (!a) return 0;
  with(a, inode);
  with(b, inode);
  return 0;
}
)"),
              ElementsAre("fuse_lookup | takes inode.i_rwsem of inode | "
                          "holds nothing"));
}

// A function that is called so often, each time with something else, that it is
// run once for all the calls that are left.
TEST(Locks, OfManyCallsThatDiffer) {
  std::string calls;
  constexpr int kCalls = 20;  // more than locks.cc's kMostTimes
  for (int i = 0; i < kCalls; ++i) {
    absl::StrAppend(&calls, "  deep(", i, ", &fuse_mutex, inode);\n");
  }
  constexpr std::string_view deep = R"(
static struct mutex fuse_mutex;
static void deep(int n, struct mutex *lock, struct inode *inode) {
  if (n != 18) return;
  mutex_lock(lock);
  inode_lock(inode);
  inode_unlock(inode);
  mutex_unlock(lock);
}
)";
  std::string code =
      absl::StrCat(deep, "int fuse_lookup(struct inode *inode, int n) {\n",
                   calls, "  deep(n, &fuse_mutex, inode);\n  return 0;\n}\n");
  EXPECT_THAT(RowsOf(code),
              ElementsAre("fuse_lookup | takes fuse_mutex | holds nothing",
                          "fuse_lookup | takes inode.i_rwsem of inode | "
                          "holds fuse_mutex"));
  EXPECT_THAT(RowsWith(code, "  mutex_unlock(lock);\n", ""),
              ElementsAre("fuse_lookup not derived: locks: fuse_lookup: it "
                          "calls deep in too many ways, and that changes the "
                          "locks"));
}

// One that takes no lock that is known, and calls only what may take one.
TEST(Locks, WhatMayTakeOneIsLookedAt) {
  EXPECT_THAT(RowsOf(R"(
void lock_it(struct inode *inode);
void fuse_other(struct inode *inode) { lock_it(inode); }
)"),
              ElementsAre("fuse_other not derived: locks: fuse_other: it calls "
                          "lock_it, which may have a lock"));
  EXPECT_THAT(RowsOf(R"(
struct operations { void (*inode_lock)(struct inode *inode); };
void fuse_other(struct operations *to, struct inode *inode) {
  to->inode_lock(inode);
}
)"),
              ElementsAre("fuse_other not derived: locks: fuse_other: it calls "
                          "inode_lock, which may have a lock"));
}

TEST(Locks, AFolioThatMayBeLockedIsRefused) {
  EXPECT_THAT(RowsWith(kWrite, "f_mapping, 0, 6, 0", "f_mapping, 0, ia->n, 0"),
              ElementsAre(HasSubstr("not derived: locks: fuse_perform: it asks "
                                    "for a folio")));
}

// A request that no row knows.
TEST(Locks, OfARequestThatIsNotKnown) {
  EXPECT_THAT(RowsOf(R"(
struct fuse_args *made(void);
int fuse_ask(struct inode *inode) { return fuse_simple_request(made()); }
)"),
              ElementsAre("fuse_ask | waits for ? | holds nothing"));
  EXPECT_THAT(RowsOf(R"(
int fuse_ask(struct inode *inode) {
  return fuse_simple_request((struct fuse_args *)16);
}
)"),
              ElementsAre("fuse_ask | waits for ? | holds nothing"));
}

// As fuse_file_write_iter and __fuse_direct_IO: who calls an entry of a table
// says whether it writes.
constexpr std::string_view kDirection = R"(
static long fuse_direct(struct file *file, struct iov_iter *iter) {
  struct inode *inode = file_inode(file);
  if (iov_iter_rw(iter)) return 0;
  inode_lock(inode);
  inode_unlock(inode);
  return 0;
}
static long fuse_write_iter(struct file *file, struct iov_iter *iter) {
  return fuse_direct(file, iter);
}
static long fuse_read_iter(struct file *file, struct iov_iter *iter) {
  return fuse_direct(file, iter);
}
long fuse_any(struct file *file, struct iov_iter *iter) {
  return fuse_direct(file, iter);
}
const struct file_operations fuse_ops = {
  .write_iter = fuse_write_iter, .read_iter = fuse_read_iter,
};
)";

TEST(Locks, OfAnEntryByWhatItIsCalledFor) {
  EXPECT_THAT(RowsOf(kDirection),
              ElementsAre("fuse_any | takes inode.i_rwsem of file->f_inode | "
                          "holds nothing",
                          "fuse_read_iter | takes inode.i_rwsem of "
                          "file->f_inode | holds nothing"));
}

// As guard() and scoped_guard() (include/linux/cleanup.h), which let go of the
// lock where their scope ends, and beside them a variable that is freed there.
constexpr std::string_view kGuards = R"(
int fuse_lookup(struct inode *inode, struct fuse_inode *fi) {
  void *made __attribute__((cleanup(free_it))) = d_find(inode);
  void *none __attribute__((cleanup(free_it)));
  struct fuse_args args = { .opcode = FUSE_LOOKUP };
  class_rwsem_read_t guard
      __attribute__((cleanup(class_rwsem_read_destructor))) =
          class_rwsem_read_constructor(&inode->i_rwsem);
  for (class_mutex_t scope __attribute__((cleanup(class_mutex_destructor))) =
           class_mutex_constructor(&fi->mutex);
       class_mutex_lock_ptr(&scope) || !0; ({ goto done; }))
    if (0) {
    done:
      break;
    } else {
      if (fails()) return fuse_simple_request(&args);
    }
  args.opcode = FUSE_READ;
  return fuse_simple_request(&args);
}
int fuse_other(struct inode *inode, struct fuse_inode *fi) {
  struct fuse_args args = { .opcode = FUSE_READ };
  fuse_lookup(inode, fi);
  return fuse_simple_request(&args);
}
)";

TEST(Locks, OfAGuardUntilItsScopeEnds) {
  EXPECT_THAT(
      RowsOf(kGuards),
      ElementsAre("fuse_other | takes fuse_inode.mutex of fi | "
                  "holds shared inode.i_rwsem of inode",
                  "fuse_other | takes shared inode.i_rwsem of inode | "
                  "holds nothing",
                  "fuse_other | waits for FUSE_LOOKUP | holds fuse_inode.mutex "
                  "of fi and shared inode.i_rwsem of inode",
                  "fuse_other | waits for FUSE_READ | "
                  "holds nothing or shared inode.i_rwsem of inode"));
}

// A list: what is in it is no longer named, and the run ends.
TEST(Locks, OfWhatIsInAList) {
  EXPECT_THAT(RowsOf(R"(
int fuse_lookup(struct dentry *entry) {
  while (entry) {
    inode_lock(entry->d_inode);
    inode_unlock(entry->d_inode);
    entry = entry->next;
  }
  return 0;
}
)"),
              Contains("fuse_lookup | takes inode.i_rwsem of entry->d_inode | "
                       "holds nothing"));
}

TEST(Locks, OfTwoOfOneNameEachIsAnother) {
  EXPECT_THAT(RowsOf(R"(
int fuse_lookup(struct inode *inode) {
  struct inode *next = ilookup(1);
  inode_lock(next);
  next = ilookup(2);
  inode_lock(next);
  look(inode);
  inode_unlock(next);
  return 0;
}
)"),
              Contains("fuse_lookup | takes inode.i_rwsem of another next in "
                       "fuse_lookup | holds inode.i_rwsem of next in "
                       "fuse_lookup"));
  EXPECT_THAT(RowsOf(R"(
int fuse_lookup(struct address_space *mapping) {
  struct folio *folio = __filemap_get_folio(mapping, 0, 2, 0);
  if (IS_ERR(folio)) return 0;
  look(__filemap_get_folio(mapping, 1, 2, 0));
  folio_unlock(folio);
  return 0;
}
)"),
              ElementsAre("fuse_lookup | takes folio.flags of a folio of the "
                          "cache | holds nothing",
                          "fuse_lookup | takes folio.flags of another folio of "
                          "the cache | holds folio.flags of a folio of the "
                          "cache"));
}

// What is refused, and why.
struct Refused {
  std::string_view body;
  std::string_view why;
};

TEST(Locks, WhatIsRefusedSaysWhy) {
  for (const Refused &one : std::vector<Refused>{
           {.body = "inode_lock(inode); inode_lock(inode);",
            .why = "it takes `inode.i_rwsem of inode` twice"},
           {.body = "inode_lock(inode); lock_it(inode);",
            .why = "it calls lock_it, which may have a lock"},
           {.body = "inode_lock(inode); give(&fi->mutex);",
            .why = "it calls give, which may have a lock"},
           {.body =
                "struct inode *a = ilookup(1); inode_lock(a); a = ilookup(2);"
                "inode_lock(a); inode_unlock(ilookup(3));",
            .why = "it lets go of `inode.i_rwsem of ilookup(3) in "
                   "fuse_lookup`, not "
                   "known which"},
           {.body = "mutex_lock((struct mutex *)16);",
            .why = "it has a lock that is not known"},
       }) {
    EXPECT_THAT(
        RowsOf(absl::StrCat(
            "void lock_it(struct inode *inode);\n"
            "void give(struct mutex *lock);\n"
            "struct inode *(*from)(void);\n"
            "int fuse_lookup(struct inode *inode, struct fuse_inode *fi) {\n",
            one.body, "return 0; }")),
        ElementsAre(absl::StrCat(
            "fuse_lookup not derived: locks: fuse_lookup: ", one.why)));
  }
}

}  // namespace
}  // namespace dcfs

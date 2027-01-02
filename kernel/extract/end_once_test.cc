// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether a request's `end` runs at most once, and never when sending it
// failed (end_once.h), on a small fs/fuse with the shapes of the kernels' own,
// and on one change of it at a time that breaks what is to be shown.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
#include "kernel/extract/end_once.h"

#include <array>
#include <deque>
#include <memory>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/no_destructor.h"
#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/end_unproved.h"

namespace dcfs {
namespace {

using ::testing::Contains;
using ::testing::Each;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::IsSupersetOf;
using ::testing::Not;
using ::testing::UnorderedElementsAre;

constexpr std::string_view kHeader = R"(
# 1 "include/linux/types.h"
typedef unsigned long size_t;
typedef _Bool bool;
typedef unsigned gfp_t;
typedef struct { int refs; } refcount_t;
struct list_head { struct list_head *next, *prev; };
# 1 "include/linux/kernel.h"
int ask(void);
void look(void *p);
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
# 1 "include/linux/err.h"
void *ERR_PTR(long error);
long PTR_ERR(const void *ptr);
void *ERR_CAST(const void *ptr);
bool IS_ERR(const void *ptr);
int PTR_ERR_OR_ZERO(const void *ptr);
# 1 "include/linux/printk.h"
int _printk(const char *fmt, ...);
# 1 "include/linux/slab.h"
enum { ___GFP_IO_BIT, ___GFP_ZERO_BIT, ___GFP_NOFAIL_BIT };
struct kmem_cache;
struct page;
void *kmem_cache_alloc_noprof(struct kmem_cache *cache, gfp_t flags);
void kmem_cache_free(struct kmem_cache *cache, void *p);
void *give(size_t size);
void *kmalloc_noprof(size_t size, gfp_t flags);
static inline void *kzalloc_noprof(size_t size, gfp_t flags) {
  return kmalloc_noprof(size, flags | (1U << ___GFP_ZERO_BIT));
}
void kfree(const void *p);
# 1 "include/linux/refcount.h"
void refcount_set(refcount_t *r, int n);
void refcount_inc(refcount_t *r);
bool refcount_dec_and_test(refcount_t *r);
unsigned refcount_read(const refcount_t *r);
# 1 "include/linux/list.h"
void INIT_LIST_HEAD(struct list_head *list);
void list_add_tail(struct list_head *one, struct list_head *head);
static inline void list_move_tail(struct list_head *one,
                                  struct list_head *head) {
  one->prev->next = one->next;
  one->next->prev = one->prev;
  list_add_tail(one, head);
}
void list_del(struct list_head *one); void list_del_init(struct list_head *one);
int list_empty(const struct list_head *head);
static inline struct list_head *same_list(struct list_head *one) { return one; }
static inline void keep_in(struct list_head *one, struct list_head *head) {
  head->next = one;
}
static inline struct list_head *keep_and_give(struct list_head *one,
                                              struct list_head *head) {
  head->next = one;
  return one;
}
static inline void by_asm(struct list_head *one) { __asm__("" : : "r"(one)); }
# 1 "include/linux/kref.h"
static inline bool put_ref(refcount_t *refs) {
  return refcount_dec_and_test(refs);
}
struct kref { refcount_t refcount; };
static inline int kref_put(struct kref *kref, void (*release)(struct kref *kref)) {
  if (refcount_dec_and_test(&kref->refcount)) {
    release(kref);
    return 1;
  }
  return 0;
}
static inline struct kref *same_ref(struct kref *kref) { return kref; }
static inline void put_one(struct kref *one, struct kref *two,
                           void (*release)(struct kref *kref)) {
  if (refcount_read(&two->refcount)) release(one);
}
static inline void put_both(struct kref *one, struct kref *two,
                            void (*release)(struct kref *kref)) {
  release(one);
  release(two);
}
static inline void put_other(struct kref *kref, void (*release)(struct kref *kref),
                             void (*other)(struct kref *kref)) {
  release = other;
  release(kref);
}
# 1 "include/linux/workqueue.h"
struct work_struct { void *data; void (*func)(struct work_struct *); };
struct workqueue_struct;
bool queue_work(struct workqueue_struct *wq, struct work_struct *work);
# 1 "include/linux/rbtree.h"
struct rb_node { unsigned long __rb_parent_color; struct rb_node *left; };
#define RB_CLEAR_NODE(node) \
  ((node)->__rb_parent_color = (unsigned long)(node))
struct rb_root { struct rb_node *node; };
void rb_erase(struct rb_node *node, struct rb_root *root);
# 1 "include/linux/wait.h"
struct wait_queue_head { int v; };
struct lock_class_key;
void __init_waitqueue_head(struct wait_queue_head *wq, const char *name,
                           struct lock_class_key *key);
#define init_waitqueue_head(wq) __init_waitqueue_head(wq, "wq", (void *)0)
static inline long prepare_to_wait_event(struct wait_queue_head *wq) {
  long ret = 0;
  if (ask()) ret = -512;
  return ret;
}
static inline long wait_wide(struct wait_queue_head *wq) {
  long ret = 0;
  if (ask()) ret = 1L << 32;
  return ret;
}
#define wait_event_killable(wait, wq, condition) ({              \
  int __ret = 0;                                                 \
  for (;;) {                                                     \
    long __int = wait(&(wq));                                    \
    if (condition) break;                                        \
    if (__int) { __ret = __int; break; }                         \
  }                                                              \
  __ret;                                                         \
})
# 1 "include/asm-generic/bitops/bits.h"
void set_bit(long nr, volatile unsigned long *addr);
# 1 "arch/x86/include/asm/other.h"
bool ask_two(long nr, const volatile unsigned long *addr);
# 1 "arch/x86/include/asm/bitops.h"
void clear_bit(long nr, volatile unsigned long *addr);
# 1 "include/asm-generic/bitops/bits.h"
bool test_and_set_bit(long nr, volatile unsigned long *addr);
bool test_and_clear_bit(long nr, volatile unsigned long *addr);
void change_bit(long nr, volatile unsigned long *addr);
void ___set_bit(unsigned long nr, volatile unsigned long *addr);
void generic___set_bit(unsigned long nr, volatile unsigned long *addr);
void ___clear_bit(unsigned long nr, volatile unsigned long *addr);
bool ___test_and_set_bit(unsigned long nr, volatile unsigned long *addr);
bool _test_bit(unsigned long nr, const volatile unsigned long *addr);
bool const_test_bit(unsigned long nr, const volatile unsigned long *addr);
#define bitop(op, nr, addr)                                      \
  ((__builtin_constant_p(nr) &&                                  \
    __builtin_constant_p((unsigned long)(addr) != 0UL) &&        \
    (unsigned long)(addr) != 0UL &&                              \
    __builtin_constant_p(*(const unsigned long *)(addr)))        \
       ? generic##op(nr, addr) : op(nr, addr))
#define __set_bit(nr, addr) bitop(___set_bit, nr, addr)
#define __clear_bit(nr, addr) ___clear_bit(nr, addr)
#define __test_and_set_bit(nr, addr) ___test_and_set_bit(nr, addr)
#define test_bit(nr, addr)                                       \
  ((__builtin_constant_p(nr) &&                                  \
    __builtin_constant_p((unsigned long)(addr) != 0UL) &&        \
    (unsigned long)(addr) != 0UL &&                              \
    __builtin_constant_p(*(const unsigned long *)(addr)))        \
       ? const_test_bit(nr, addr) : _test_bit(nr, addr))
# 1 "include/linux/kernel.h"
#ifdef SINCE_7_3
#define container_of(ptr, type, member) ({                       \
  _Static_assert(1, "the types match");                          \
  (type *)((void *)(ptr) - __builtin_offsetof(type, member));    \
})
#else
#define container_of(ptr, type, member) ({                       \
  void *__mptr = (void *)(ptr);                                  \
  ((type *)(__mptr - __builtin_offsetof(type, member)));         \
})
#endif
#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_first_entry(ptr, type, member) \
  list_entry((ptr)->next, type, member)
#define list_first_entry_or_null(ptr, type, member) ({           \
  struct list_head *head__ = (ptr);                              \
  struct list_head *pos__ = head__->next;                        \
  pos__ != head__ ? list_entry(pos__, type, member) : (void *)0; \
})
#define WRITE_ONCE(x, val)                                       \
  do { *(volatile typeof(x) *)&(x) = (val); } while (0)
# 1 "include/linux/uio.h"
struct iov_iter;
typedef long ssize_t;
typedef unsigned iov_iter_extraction_t;
ssize_t iov_iter_extract_pages(struct iov_iter *i, struct page ***pages,
                               size_t maxsize, unsigned maxpages,
                               iov_iter_extraction_t extraction_flags,
                               size_t *offset0);
size_t iov_iter_single_seg_count(const struct iov_iter *i);
void iov_iter_revert(struct iov_iter *i, size_t bytes);
struct iov_iter *ask_iterator(void);
unsigned long ask_size(void);
# 1 "include/linux/fs.h"
struct file { void *private_data; };
struct file_operations {
  int (*open)(struct file *);
  int (*read)(struct file *);
};
extern const struct file_operations ext_fops;
struct io_uring_cmd { unsigned char pdu[32]; };
#define io_uring_cmd_to_pdu(cmd, pdu_type)                       \
  ((void)sizeof(pdu_type), ((pdu_type *)&(cmd)->pdu))
struct iomap_writepage_ctx { void *wb_ctx; };
# 1 "include/linux/alloc_tag.h"
bool mem_alloc_profiling_enabled(void);
# 1 "include/linux/slab.h"
#define kzalloc_obj(x, gfp) ({                                   \
  const size_t __obj_size = sizeof(x);                           \
  (x *)({                                                        \
    void *_res;                                                  \
    if (mem_alloc_profiling_enabled()) {                         \
      _res = kzalloc_noprof(__obj_size, (gfp));                  \
    } else {                                                     \
      _res = kzalloc_noprof(__obj_size, (gfp));                  \
    }                                                            \
    _res;                                                        \
  });                                                            \
})
struct fuse_req;
extern int ext_hdr_var;
#define TRACE_EVENT(name, params)                   \
  struct trace_raw_##name { int x; };               \
  static int trace_var_##name;                      \
  static void trace_##name params { (void)trace_var_##name; }
# 1 "fs/fuse/dev.c"
enum fuse_req_flag {
  FR_ISREPLY, FR_FORCE, FR_BACKGROUND, FR_WAITING, FR_ABORTED, FR_INTERRUPTED,
  FR_LOCKED, FR_PENDING, FR_SENT, FR_FINISHED, FR_PRIVATE, FR_ASYNC, FR_URING
};
struct fuse_in_arg { unsigned size; const void *value; };
struct fuse_args {
  unsigned opcode;
  _Bool force:1;
  _Bool noreply:1;
  _Bool abort_on_kill:1;
  void (*end)(struct fuse_args *args, int error);
  struct fuse_in_arg in_args[2];
};
struct fuse_req {
  struct list_head list;
  struct list_head intr_entry;
  refcount_t count;
  unsigned long flags;
  struct { int error; } out;
  struct wait_queue_head waitq;
  struct fuse_args *args;
  struct fuse_chan *chan;
  struct fuse_ring_queue *ring_queue;
  void *ring_entry;
};
struct fuse_ring_ent {
  struct list_head list;
  struct fuse_req *fuse_req;
};
struct fuse_uring_pdu {
  struct fuse_ring_ent *ent;
};
void register_filesystem(struct file_system_type *fs);
void unregister_filesystem(struct file_system_type *fs);
struct fuse_iqueue;
struct fuse_iqueue_ops {
  void (*send_req)(struct fuse_iqueue *fiq, struct fuse_req *req);
};
extern const struct fuse_iqueue_ops ext_fiq_ops;
struct file_system_type {
  void (*kill_sb)(struct fuse_chan *fch);
};
struct fuse_iqueue {
  const struct fuse_iqueue_ops *ops;
  struct list_head pending;
  int connected;
};
struct fuse_ring_queue {
  struct list_head fuse_req_bg_queue;
  struct list_head fuse_req_queue;
  _Bool stopped;
};
struct fuse_ring { struct fuse_ring_queue **queues; };
struct fuse_chan {
  struct fuse_iqueue iq;
  struct list_head bg_queue;
  struct fuse_ring *ring;
  struct kmem_cache *cache;
  int connected;
};
long __fuse_simple_request(struct fuse_chan *fch, struct fuse_args *args);
int fuse_simple_background(struct fuse_chan *fch, struct fuse_args *args,
                           unsigned gfp);
int fuse_simple_notify_reply(struct fuse_chan *fch, struct fuse_args *args);
)";

constexpr std::string_view kDev = R"(
TRACE_EVENT(fuse_request_send, (const struct fuse_req *req, int err))
static void *__attribute__((section(".discard.addressable")))
    __discard_sym = (void *)0;
static int __attribute__((section(".rodata.test"))) __rodata_sym;
union plain_union { int a; long b; };
static void fuse_request_init(struct fuse_chan *fch, struct fuse_req *req) {
  __asm__ volatile("" ::: "memory");
  do { int barrier_i = 0; barrier_i = 1; barrier_i += 1;
       int *bp = (void *)0; bp = (void *)0;
       (void)barrier_i; (void)bp; } while (0);
  INIT_LIST_HEAD(&req->list);
  INIT_LIST_HEAD(&req->intr_entry);
  init_waitqueue_head(&req->waitq);
  refcount_set(&req->count, 1);
  __set_bit(FR_PENDING, &req->flags);
  req->chan = fch;
}
static struct fuse_req *fuse_request_alloc(struct fuse_chan *fch,
                                           unsigned flags) {
  struct fuse_req *req = kmem_cache_alloc_noprof(
      fch->cache, flags | +(1U << ___GFP_ZERO_BIT));
  if (!req) return (void *)0;
  fuse_request_init(fch, req);
  return req;
}
static struct fuse_req *fuse_request_alloc_wrap(struct fuse_chan *fch,
                                                unsigned flags) {
  return fuse_request_alloc(fch, flags);
}
static void fuse_request_free(struct fuse_req *req) {
  struct { struct fuse_req *req; } cs = { .req = req };
  if (test_bit(FR_ABORTED, &cs.req->flags)) {}
  if (!list_empty(&req->intr_entry)) look(req->chan);
  kmem_cache_free(req->chan->cache, req);
}
static void fuse_put_request(struct fuse_req *req) {
  if (__builtin_expect(refcount_dec_and_test(&req->count), 0)) {
    if (test_bit(FR_WAITING, &req->flags)) __clear_bit(FR_WAITING, &req->flags);
    fuse_request_free(req);
  }
}
static struct fuse_req *fuse_get_req(struct fuse_chan *fch, _Bool bg) {
  struct fuse_req *req;
  int err = -107;
  if (!fch->connected) goto out;
  req = fuse_request_alloc(fch, 1U << ___GFP_IO_BIT);
  err = -12;
  if (!req) goto out;
  __set_bit(FR_WAITING, &req->flags);
  if (bg) __set_bit(FR_BACKGROUND, &req->flags);
  return req;
out:
  return ERR_PTR(err);
}
void fuse_request_end(struct fuse_req *req) {
  if (test_and_set_bit(FR_FINISHED, &req->flags))
    goto put_request;
  int seen = 0;
  seen = 1;
  if (seen == 1) {}
  if (ask()) test_and_clear_bit(FR_WAITING, &req->flags);
  if (ask()) test_and_set_bit(FR_WAITING, &req->flags);
  if (ask()) trace_fuse_request_send(req, 0);
  if (test_bit(FR_ASYNC, &req->flags))
    req->args->end(req->args, req->out.error);
put_request:
  fuse_put_request(req);
}
static void fuse_dev_queue_req(struct fuse_iqueue *fiq, struct fuse_req *req) {
  if (fiq->connected) {
    list_add_tail(&req->list, &fiq->pending);
  } else {
    req->out.error = -107;
    clear_bit(FR_PENDING, &req->flags);
    if (ask()) test_and_clear_bit(FR_WAITING, &req->flags);
    struct fuse_req *pos = req, *n = req;
    for (; ask(); pos = n, n = list_entry(n->list.next, struct fuse_req, list))
      if (ask()) break;
    struct fuse_ring_ent *ep = req->ring_entry, *en = ep;
    for (; ep && ask();
         ep = en, en = list_entry(en->list.next, struct fuse_ring_ent, list))
      if (ask()) break;
    fuse_request_end(req);
  }
}
static const struct fuse_iqueue_ops fuse_dev_fiq_ops = {
  .send_req = fuse_dev_queue_req,
};
static void fuse_install_fiq_ops_ptr(struct fuse_iqueue *fiq,
                                     const struct fuse_iqueue_ops *ops) {
  WRITE_ONCE(fiq->ops, ops);
}
static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {
  const struct fuse_iqueue_ops *cur = fiq->ops;
  if (cur) {
    WRITE_ONCE(fiq->ops, &fuse_dev_fiq_ops);
  }
  if (ask()) fuse_install_fiq_ops_ptr(fiq, &fuse_dev_fiq_ops);
}
static void fuse_send_one(struct fuse_iqueue *fiq, struct fuse_req *req) {
  fiq->ops->send_req(fiq, req);
}
static void fuse_args_to_req(struct fuse_req *req, struct fuse_args *args) {
  req->args = args;
  if (args->end) __set_bit(FR_ASYNC, &req->flags);
}
static _Bool fuse_uring_queue_bq_req(struct fuse_req *req) {
  struct fuse_ring *ring = req->chan->ring;
  struct fuse_ring_queue *queue = ring ? ring->queues[0] : (void *)0;
  if (!queue) return 0;
  if (queue->stopped) return 0;
  set_bit(FR_URING, &req->flags);
  req->ring_queue = queue;
  list_add_tail(&req->list, &queue->fuse_req_bg_queue);
  struct fuse_req *queued =
      list_first_entry_or_null(&queue->fuse_req_queue, struct fuse_req, list);
  if (queued) list_del_init(&queued->list);
  return 1;
}
static void uring_set_ent(struct io_uring_cmd *cmd,
                          struct fuse_ring_ent *ent, struct fuse_req *req) {
  struct fuse_uring_pdu *pdu = io_uring_cmd_to_pdu(cmd, struct fuse_uring_pdu);
  pdu->ent = ent;
  if (ask()) _printk("%p", ent);
  req->ring_entry = ent;
}
static struct fuse_ring_ent *uring_get_ent(struct io_uring_cmd *cmd,
                                           struct fuse_req *req) {
  struct fuse_uring_pdu *pdu = io_uring_cmd_to_pdu(cmd, struct fuse_uring_pdu);
  struct fuse_ring_ent *e = req->ring_entry;
  if (e) return e;
  return pdu->ent;
}
static int fuse_request_queue_background(struct fuse_req *req) {
  struct fuse_chan *fch = req->chan;
  _Bool queued = 0;
  int pre = 1;
  (void)pre;
  __set_bit(FR_ISREPLY, &req->flags);
  if (fch->ring) {
    trace_fuse_request_send(req, 0);
    return fuse_uring_queue_bq_req(req);
  }
  if (fch->connected) {
    list_add_tail(&req->list, &fch->bg_queue);
    queued = 1;
  }
  return queued;
}
static int fuse_queue_bg_ret1(struct fuse_req *req) {
  fuse_request_queue_background(req);
  return 1;
}
static void fuse_adjust_compat(struct fuse_args *args) {
  if (args) args->opcode = args->opcode;
}
long __fuse_simple_request(struct fuse_chan *fch, struct fuse_args *args) {
  struct fuse_req *req;
  if (args->force) {
    req = fuse_request_alloc(fch, (1U << ___GFP_IO_BIT) |
                                      (1U << ___GFP_NOFAIL_BIT));
    __set_bit(FR_WAITING, &req->flags);
    __set_bit(FR_FORCE, &req->flags);
  } else {
    req = fuse_get_req(fch, 0);
    if (IS_ERR(req)) return PTR_ERR(req);
  }
  fuse_adjust_compat(args);
  fuse_args_to_req(req, args);
  if (!args->noreply) __set_bit(FR_ISREPLY, &req->flags);
  refcount_inc(&req->count);
  fuse_send_one(&fch->iq, req);
  while (!test_bit(FR_FINISHED, &req->flags)) ask();
  long ret = req->out.error;
  fuse_put_request(req);
  return ret;
}
static inline long fuse_simple_request(struct fuse_chan *fch,
                                       struct fuse_args *args) {
  return __fuse_simple_request(fch, args);
}
# 1 "fs/fuse/fuse_i.h"
static long fuse_hdr_request(struct fuse_chan *fch, struct fuse_args *args) {
  return __fuse_simple_request(fch, args);
}
static int fuse_bg_wrap(struct fuse_chan *fch, struct fuse_args *args);
# 1 "fs/fuse/dev.c"
int fuse_simple_background(struct fuse_chan *fch, struct fuse_args *args,
                           unsigned gfp) {
  struct fuse_req *req;
  if (args->force) {
    req = fuse_request_alloc(fch, gfp);
    if (__builtin_expect(!req, 0)) return -12;
    __set_bit(FR_BACKGROUND, &req->flags);
  } else {
    req = fuse_get_req(fch, 1);
    if (IS_ERR(req)) return PTR_ERR(req);
  }
  fuse_args_to_req(req, args);
  if (!fuse_request_queue_background(req)) {
    fuse_put_request(req);
    return -107;
  }
  return 0;
}
int fuse_simple_notify_reply(struct fuse_chan *fch, struct fuse_args *args) {
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (IS_ERR(req)) return PTR_ERR(req);
  __clear_bit(FR_ISREPLY, &req->flags);
  req->out.error = 0;
  if (ask()) {
    struct fuse_req *r_tmp = fuse_get_req(fch, 0);
    if (!IS_ERR(r_tmp)) fuse_put_request(r_tmp);
    struct fuse_req *r2 = list_first_entry_or_null(
        &fch->bg_queue, struct fuse_req, list);
    if (r2) list_add_tail(&r2->list, &fch->bg_queue);
  }
  fuse_args_to_req(req, args);
  fuse_send_one(&fch->iq, req);
  return 0;
}
# 1 "fs/fuse/fuse_i.h"
static int fuse_bg_wrap(struct fuse_chan *fch, struct fuse_args *args) {
  int err = fuse_simple_background(fch, args, 0);
  int x = 0;
  x = 1;
  (void)x;
  return err;
}
# 1 "fs/fuse/dev.c"
struct fuse_dev { int id; };
int fuse_ext_dummy_open(struct file *file);
static int fuse_dev_open_helper(struct file *file, struct fuse_dev *fud) {
  if (ask()) fuse_ext_dummy_open(file);
  file->private_data = fud;
  return 0;
}
static int fuse_dev_open(struct file *file) {
  struct fuse_dev *fud = kzalloc_noprof(sizeof(*fud), 0);
  return fuse_dev_open_helper(file, fud);
}
int fuse_ext_dummy_open(struct file *file) { (void)file; return 0; }
static const struct file_operations fuse_dev_operations = {
  .open = fuse_dev_open,
  .read = fuse_ext_dummy_open,
};
# 1 "fs/fuse/file.c"
struct opaque_ext;
struct spinlock { int raw; };
struct fuse_io_priv {
  struct kref refs; int async; int size; struct spinlock lock;
  struct work_struct work;
  void (*release)(struct kref *);
};
struct fuse_io_args {
  struct fuse_args args;
  struct fuse_io_priv *io;
  struct opaque_ext *op;
  struct fuse_io_args *next;
  void *tail;
  int n;
  int arr[2];
  _Bool done;
};
struct fuse_writepage_args { struct fuse_io_args ia; struct list_head list; int m; };
struct fuse_release_args { struct fuse_args args; int *inode; };
union fuse_file_args {
  struct { unsigned fh; } open_outarg;
  struct fuse_release_args release_args;
};
struct fuse_file {
  struct fuse_chan *fch;
  refcount_t count;
  union fuse_file_args *args;
};
struct fuse_fill_read_data {
  struct fuse_chan *fch;
  struct fuse_io_args *ia;
  struct fuse_io_args *ia2;
  struct fuse_writepage_args *wpa;
  _Bool async;
};
struct folio { int idx; };
struct iomap_read_folio_ctx;
struct iomap_read_ops {
  unsigned :0;
  void (*read_folio_range)(struct iomap_read_folio_ctx *ctx);
  void (*submit_read)(struct iomap_read_folio_ctx *ctx);
  int flags;
};
struct iomap_read_folio_ctx {
  const struct iomap_read_ops *ops;
  void *read_ctx;
  struct folio *cur_folio;
};
void iomap_readahead(struct iomap_read_folio_ctx *ctx);
void iomap_readahead_ops(const struct iomap_read_ops *ops,
                         struct iomap_read_folio_ctx *ctx);
void unfollowed_iomap(struct iomap_read_folio_ctx *ctx);
static void fuse_read_end(struct fuse_args *args, int err) {
  struct fuse_io_args *ia = container_of(args, struct fuse_io_args, args);
  kfree(ia);
}
static void fuse_writepage_end(struct fuse_args *args, int err) {
  struct fuse_writepage_args *wpa =
      container_of(args, struct fuse_writepage_args, ia.args);
  struct fuse_args *sub = wpa ? &wpa->ia.args : (void *)0;
  _Bool has_wpa = wpa;
  if (sub == (void *)0) return;
  if (has_wpa && sub != (void *)0 && (wpa || (void *)0)) {
    (void)sizeof(*wpa);
    struct fuse_writepage_args *next = list_first_entry_or_null(
        &wpa->list, struct fuse_writepage_args, list);
    if (next) {
      list_del_init(&next->list);
      if (ask()) fuse_simple_background((void *)0, &next->ia.args, 0);
    }
  }
  kmem_cache_free((void *)0, wpa);
}
static void fuse_release_end(struct fuse_args *args, int err) { kfree(args); }
struct fuse_file *fuse_file_alloc(struct fuse_chan *fch) {
  struct fuse_file *ff = kzalloc_noprof(sizeof(*ff), 0);
  if (!ff) return (void *)0;
  ff->fch = fch;
  ff->args = kzalloc_noprof(sizeof(*ff->args), 0);
  if (!ff->args) { kfree(ff); return (void *)0; }
  refcount_set(&ff->count, 1);
  return ff;
}
static int fuse_file_open_cb(struct file *file) {
  struct fuse_file *ff = file->private_data;
  return ff ? 0 : -12;
}
static const struct file_operations fuse_file_operations = {
  .open = fuse_file_open_cb,
};
void fuse_file_put(struct fuse_file *ff, _Bool sync) {
  if (refcount_dec_and_test(&ff->count)) {
    struct fuse_release_args *ra = &ff->args->release_args;
    struct fuse_args *args = ra ? &ra->args : (void *)0;
    if (!args) {
    } else if (sync) {
      fuse_simple_request(ff->fch, args);
      fuse_release_end(args, 0);
    } else {
      args->end = fuse_release_end;
      if (fuse_simple_background(ff->fch, args, 0))
        fuse_release_end(args, -107);
    }
    kfree(ff);
  }
}
static struct fuse_io_args *fuse_io_alloc(void) {
  return kzalloc_obj(struct fuse_io_args, 0);
}
static void fuse_send_readpages(struct fuse_io_args *ia, struct fuse_chan *fch,
                                _Bool async) {
  int err = 0;
  if (async) {
    ia->args.end = fuse_read_end;
    err = fuse_simple_background(fch, &ia->args, 0);
    if (!err) return;
  } else {
    err = (int)fuse_simple_request(fch, &ia->args);
  }
  fuse_read_end(&ia->args, err);
}
static void fuse_handle_readahead(struct fuse_fill_read_data *data) {
  struct fuse_io_args *ia = data->ia;
  if (ia && ask()) {
    fuse_send_readpages(ia, data->fch, ask());
    data->ia = (void *)0;
    ia = (void *)0;
  }
  if (!ia) {
    if (ask()) return;
    data->ia = fuse_io_alloc();
    if (!data->ia) return;
  }
}
static void fuse_iomap_read_folio_range(struct iomap_read_folio_ctx *ctx) {
  struct fuse_fill_read_data *data = ctx->read_ctx;
  fuse_handle_readahead(data);
}
static void fuse_iomap_read_submit(struct iomap_read_folio_ctx *ctx) {
  struct fuse_fill_read_data *data = ctx->read_ctx;
  if (data->ia) fuse_send_readpages(data->ia, data->fch, ask());
}
static const struct iomap_read_ops fuse_iomap_read_ops = {
  .read_folio_range = fuse_iomap_read_folio_range,
  .submit_read = fuse_iomap_read_submit,
  .flags = 1,
};
static const struct iomap_read_ops fuse_iomap_read_ops_nosubmit = {
  .read_folio_range = fuse_iomap_read_folio_range,
  .submit_read = (void *)0,
};
static void fuse_kill_sb(struct fuse_chan *fch) {
  struct fuse_args a = {};
  fuse_simple_request(fch, &a);
}
static struct file_system_type fuse_fs_type = { .kill_sb = fuse_kill_sb };
static void fuse_init_fs(void) {
  register_filesystem(&fuse_fs_type);
  unregister_filesystem(&fuse_fs_type);
}
static void fuse_send_readpages_wrap(struct fuse_io_args *ia,
                                     struct fuse_chan *fch) {
  fuse_send_readpages(ia, fch, ask());
}
static void fuse_handle_readahead_wrap(struct fuse_fill_read_data *data) {
  fuse_handle_readahead(data);
}
static void fuse_writepage_locked(struct fuse_chan *fch,
                                  struct fuse_writepage_args *wpa);
static struct fuse_io_args *id_ia(struct fuse_io_args *ia) { return ia; }
static void fuse_iomap_direct_submit(struct iomap_read_folio_ctx *ctx) {
  struct fuse_fill_read_data *data = ctx->read_ctx;
  if (data->wpa) {
    fuse_writepage_locked(data->fch, data->wpa);
  }
  if (data->ia) {
    if (ask()) {
      data->ia = id_ia(data->ia);
    } else {
      fuse_simple_background(data->fch, &data->ia->args, 0);
      data->ia = (void *)0;
    }
  }
}
static void fuse_iomap_helper(struct iomap_read_folio_ctx *ctx) {
  iomap_readahead(ctx);
}
static const struct iomap_read_ops fuse_iomap_direct_ops = {
  .submit_read = fuse_iomap_direct_submit,
};
static struct fuse_writepage_args *fuse_writepage_args_setup(
    struct fuse_chan *fch) {
  struct fuse_writepage_args *wpa = kzalloc_noprof(sizeof(*wpa), 0);
  if (!wpa) return (void *)0;
  if (ask()) {
    wpa->ia.args.end = fuse_writepage_end;
  } else {
    wpa->ia.args.end = &fuse_writepage_end;
  }
  INIT_LIST_HEAD(&wpa->list);
  return wpa;
}
void fuse_readahead(struct fuse_chan *fch, _Bool async) {
  static int readahead_seen = 0;
  typedef int local_ctx_tag;
  local_ctx_tag tag = readahead_seen;
  (void)tag;
  struct fuse_fill_read_data data = { .fch = fch, .async = async };
  struct iomap_read_folio_ctx ctx = {
    .ops = &fuse_iomap_read_ops,
    .read_ctx = &data,
  };
  (void)ctx.cur_folio;
  struct fuse_file ff_local = {};
  union fuse_file_args *ff_local_args = ff_local.args;
  if (ff_local_args) {}
  if (ask()) {
    iomap_readahead(&ctx);
  } else if (ask()) {
    fuse_iomap_helper(&ctx);
  } else if (ask()) {
    data.wpa = fuse_writepage_args_setup(fch);
    struct iomap_read_folio_ctx dctx = {
      .ops = &fuse_iomap_direct_ops,
      .read_ctx = &data,
    };
    iomap_readahead(&dctx);
  } else {
    iomap_readahead_ops(&fuse_iomap_read_ops, &ctx);
  }
}
void fuse_read_folio(struct fuse_chan *fch, _Bool async) {
  struct fuse_fill_read_data data = { .fch = fch, .async = async };
  struct iomap_read_folio_ctx ctx = {
    .ops = &fuse_iomap_read_ops_nosubmit,
    .read_ctx = &data,
  };
  iomap_readahead(&ctx);
  if (data.ia) fuse_send_readpages(data.ia, data.fch, ask());
}
void fuse_read(struct fuse_chan *fch, _Bool async) {
  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);
  if (__builtin_expect(!ia, 0)) return;
  struct fuse_args z = {};
  memset(&z, 0, sizeof(z));
  struct fuse_ring_ent z_ent = {};
  memset(&z_ent, 0, sizeof(z_ent));
  if (ask()) fuse_simple_request(fch, &z);
  int err = 0;
  if (err == 0) {}
  if (err != -12) {}
  if (err < 0) {}
  if (-err) {}
  if ((void *)0 == ia) return;
  if (ask() && ia) {}
  if (async) {
    ia->args.end = fuse_read_end;
    err = fuse_simple_background(fch, &ia->args, 0);
    if (!err) return;
  } else {
    err = (int)fuse_simple_request(fch, &ia->args);
  }
  fuse_read_end(&ia->args, err);
}
void fuse_direct_io(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  while (ask()) {
    fuse_send_readpages(ia, fch, ask());
    ia = (void *)0;
    if (ask()) {
      ia = fuse_io_alloc();
      if (!ia) break;
    }
  }
  if (ia) kfree(ia);
}
static void fuse_writepage_locked(struct fuse_chan *fch,
                                  struct fuse_writepage_args *wpa) {
  int err = fuse_simple_background(fch, &wpa->ia.args, 0);
  if (err == -12) err = fuse_simple_background(fch, &wpa->ia.args, 0);
  if (__builtin_expect(!!err, 0)) kfree(wpa);
}
static struct fuse_io_args *fuse_io_alloc_err(void) {
  if (ask()) return ERR_PTR(-12);
  return fuse_io_alloc();
}
static struct fuse_args *id_args(struct fuse_args *a) { return a; }
static struct fuse_args *wrap_id_args(struct fuse_args *a) {
  return id_args(a);
}
static struct fuse_file *id_ff(struct fuse_file *ff) { return ff; }
static struct fuse_fill_read_data *id_data(struct fuse_fill_read_data *d) {
  return d;
}
static struct fuse_writepage_args *id_wpa(struct fuse_writepage_args *w) {
  return w;
}
static void fuse_two_async(struct fuse_chan *fch, struct fuse_io_args *a1,
                           struct fuse_io_args *a2) {
  int err;
  if (ask()) err = fuse_simple_background(fch, &a1->args, 0);
  else err = fuse_simple_background(fch, &a2->args, 0);
  if (err) {}
}
static void fuse_ro_and_send(struct fuse_io_args *ro, struct fuse_io_args *s,
                             struct fuse_chan *fch) {
  if (ro) {}
  fuse_simple_background(fch, &s->args, 0);
}
static void fuse_args_and_ff(struct fuse_io_args *ia, struct fuse_file *ff,
                             struct fuse_chan *fch) {
  if (ff) {}
  fuse_simple_background(fch, &ia->args, 0);
}
static void fuse_send_async_only(struct fuse_io_args *ia,
                                 struct fuse_chan *fch) {
  fuse_simple_background(fch, &ia->args, 0);
}
static void fuse_consume_data_ia(struct fuse_fill_read_data *d) {
  if (d->ia) fuse_simple_background(d->fch, &d->ia->args, 0);
}
struct ctx_box {
  struct iomap_read_folio_ctx ctx;
  struct iomap_read_ops ops;
};
struct plain_cnt {
  refcount_t count;
  int *p;
};
static struct fuse_req *ret_null_req(void) { return (void *)0; }
static int *ret_rodata_ptr(void) { return &__rodata_sym; }
static struct fuse_args *ret_local_args_addr(void) {
  struct fuse_args a = {};
  if (ask()) return &a;
  return (void *)0;
}
static void cleanup_int(int *p) { (void)p; }
static void fuse_l3_misc(struct fuse_chan *fch, struct fuse_file *ff,
                         struct fuse_io_args *ia, struct fuse_fill_read_data *d,
                         struct list_head *lh, struct plain_cnt *pc,
                         void *(*vfn)(void), int (*pred)(void)) {
  _Static_assert(1, "ok");
  struct local_tag { int x; } lt_var = {};
  (void)lt_var;
  __attribute__((cleanup(cleanup_int))) int guarded = 0;
  (void)guarded;
  struct fuse_io_args *uninit_ia;
  if (ask()) uninit_ia = fuse_io_alloc();
  if (uninit_ia) {}
  struct fuse_io_args *p_m = fuse_io_alloc();
  if (ask()) p_m = id_ia(p_m);
  if (p_m) {}
  struct fuse_io_args *comma_ok = (({ ; 0; }), ia);
  if (comma_ok) {}
  ({ if (ask()) {} });
  struct fuse_io_args ia_desig = { .args = { .opcode = 1 }, .arr = { [0] = 2 } };
  if (ia_desig.args.opcode) {}
  if (ask()) kfree(vfn());
  if (ask()) kfree(pc->p);
  if (ask()) {
    struct fuse_args *u = &id_ff(ff)->args->release_args.args;
    if (u) {}
  }
  struct fuse_fill_read_data uninit_d;
  uninit_d.ia = (void *)0;
  struct iomap_read_folio_ctx uctx;
  (void)uctx;
  struct iomap_read_folio_ctx nctx = { .ops = (void *)0,
                                       .read_ctx = (void *)0 };
  (void)nctx;
  struct ctx_box cb = {};
  struct iomap_read_folio_ctx mctx = { .ops = &cb.ops, .read_ctx = (void *)0 };
  (void)mctx;
  struct iomap_read_folio_ctx octx = { .ops = &fuse_iomap_read_ops,
                                       .read_ctx = (void *)0 };
  iomap_readahead(&octx);
  iomap_readahead(&cb.ctx);
  if (ask()) {
    fuse_simple_background(fch, id_args(&ia->args), 0);
    int after_decl = 0;
    after_decl = 1;
    (void)after_decl;
  }
  if (ask()) {
    struct fuse_io_args *p1 = fuse_io_alloc();
    struct fuse_io_args *p2 = p1;
    p1 = (void *)0;
    uninit_d.ia = p2;
    p2 = (void *)0;
    ia = (void *)0;
    if (ia) {}
  }
  if (ask()) refcount_dec_and_test(&pc->count);
  refcount_t *rcp = &pc->count;
  if (ask()) refcount_dec_and_test(rcp);
  if (ask()) refcount_dec_and_test(&id_ff(ff)->count);
  int raw_buf[2];
  if (ask()) memset(raw_buf, 0, sizeof(raw_buf));
  if (ask()) list_add_tail(lh, &fch->bg_queue);
  if (ask()) rb_erase((void *)0, (void *)0);
  if (ask()) list_add_tail(&id_wpa(d->wpa)->list, &fch->bg_queue);
  if (ask()) fuse_ro_and_send(ia, d->ia, fch);
  if (ask()) fuse_args_and_ff(id_ia(ia), ff, fch);
  if (ask()) fuse_send_async_only(id_data(d)->ia, fch);
  if (ask()) {
    struct fuse_fill_read_data d2 = { .fch = fch };
    union fuse_file_args *ffa = ff->args;
    struct fuse_io_args *t1 = d2.ia;
    struct fuse_io_args *t2 = d2.ia2;
    if (ffa && t1 && t2) {}
    fuse_consume_data_ia(&d2);
  }
  if (pred()) {}
}
void fuse_retrieve(struct fuse_chan *fch) {
  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);
  if (!ia) return;
  if (&ia->n != (void *)0) {}
  ia->args.end = fuse_read_end;
  if (fuse_simple_notify_reply(fch, &ia->args) != 0)
    fuse_read_end(&ia->args, -107);
}
)";

// Those of end_unproved.txt that the code above needs.
constexpr std::string_view kUnproved = R"(# why
kmem_cache_alloc_noprof | makes | include/linux/slab.h | void *(struct kmem_cache *, gfp_t) | it does
kmem_cache_free | frees | include/linux/slab.h | void (struct kmem_cache *, void *) | it does
fuse_remove_pending_req | takes-alone | fs/fuse/fuse_dev_i.h | bool (struct fuse_req *) | it does
lock_it | keeps-to-part | include/linux/spinlock.h | void (struct spinlock *) | it does
)";

UnprovedFacts Unproved() {
  absl::StatusOr<UnprovedFacts> facts = ParseUnproved(kUnproved);
  EXPECT_TRUE(facts.ok()) << facts.status();
  return facts.ok() ? *std::move(facts) : UnprovedFacts{};
}

constexpr std::string_view kNotDerived = "not derived";

struct WrongCase {
  std::string_view was;
  std::string_view is;
  std::string_view where = {};  // empty where nothing is refused
  std::string_view reason = {};
  std::string_view added = {};  // code before fuse_retrieve
  std::string_view caller_was = {};  // in kIomapCaller
  std::string_view caller_is = {};
};

constexpr std::string_view kIomapCaller = R"(
# 1 "fs/iomap/buffered-io.c"
int ask(void);
void *ext_void(void);
struct folio { int idx; };
struct folio *readahead_folio(void);
struct iomap_read_folio_ctx;
struct iomap_read_ops {
  unsigned :0;
  void (*read_folio_range)(struct iomap_read_folio_ctx *ctx);
  void (*submit_read)(struct iomap_read_folio_ctx *ctx);
  int flags;
};
struct iomap_read_folio_ctx {
  const struct iomap_read_ops *ops;
  void *read_ctx;
  struct folio *cur_folio;
};
static void iomap_noop(int x, struct folio *f) { (void)x; (void)f; }
static void iomap_read_iter(struct iomap_read_folio_ctx *ctx) {
  iomap_noop(1, ctx->cur_folio);
  const struct iomap_read_ops *ops;
  ops = ctx->ops;
  struct iomap_read_folio_ctx *same;
  same = ctx;
  void *v = ext_void();
  same->cur_folio = (struct folio *)v;
  same->cur_folio = readahead_folio();
  struct folio local_f = {};
  same->cur_folio = &local_f;
  if (ops->read_folio_range) ops->read_folio_range(same);
  if (ops->flags) same->cur_folio = (void *)0;
}
void iomap_readahead(struct iomap_read_folio_ctx *ctx) {
  struct folio fcopy = {};
  struct folio fcopy2 = fcopy;
  (void)fcopy2;
  void (*local_cb)(void) = (void *)0;
  if (local_cb) local_cb();
  int status = 0;
  while (ask()) {
    iomap_read_iter(ctx);
    status = ask();
    if (status) ctx->cur_folio = (void *)0;
  }
  if (ctx->ops->submit_read) ctx->ops->submit_read(ctx);
}
void iomap_readahead_ops(const struct iomap_read_ops *ops,
                         struct iomap_read_folio_ctx *ctx) {
  ops->read_folio_range(ctx);
}
# 1 "include/linux/iomap.h"
static inline int iomap_of_header(int n) { return n; }
)";

std::vector<std::string> RowsOf(
    std::string_view body, std::span<const std::string> prior_rows = {},
    std::string_view kernel = "k",
    const std::vector<std::string> &flags = {"-std=gnu11"},
    std::string_view caller_code = kIomapCaller) {
  std::string code = absl::StrCat(kHeader, body);
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(code, flags, "fs/fuse/dev.c");
  if (!unit.ok()) {
    ADD_FAILURE() << unit.status();
    return {};
  }
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> caller =
      ParseUnit(caller_code, flags, "fs/iomap/buffered-io.c");
  if (!caller.ok()) {
    ADD_FAILURE() << caller.status();
    return {};
  }
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  std::vector<clang::ASTContext *> callers = {&(*caller)->getASTContext()};
  return EndOnceRows(kernel, contexts, "", prior_rows, callers, {}, Unproved());
}

// The two forms of container_of: that since Linux 7.3 has no local.
constexpr std::array<std::string_view, 2> kContainerOf = {"-UNONE",
                                                          "-DSINCE_7_3"};

std::vector<std::string> RowsWithCounted(
    std::string_view body, std::string_view form = kContainerOf[0],
    std::string_view caller_code = kIomapCaller) {
  std::vector<std::string> prior = {
      "k locks fs/fuse/file.c:fuse_read | holds nothing",
      "k locks fs/fuse/file.c:fuse_read | count=ignored",
      "k counted fs/fuse/file.c:fuse_file_put | count=fuse_file.count "
      "| held in=-",
      "k counted fs/fuse/file.c:put_held | count=held.count | held in=-"};
  return RowsOf(body, prior, "k", {"-std=gnu11", std::string(form)},
                caller_code);
}

std::string With(
    const std::vector<std::pair<std::string_view, std::string_view>> &changes) {
  std::string code(kDev);
  for (const auto &[was, is] : changes) {
    EXPECT_THAT(code, HasSubstr(was));
    code = absl::StrReplaceAll(code, {{was, is}});
  }
  return code;
}

// Those of `rows` that refuse something.
std::vector<std::string> RefusedIn(std::vector<std::string> rows) {
  std::erase_if(rows, [](const std::string &row) {
    return !absl::StrContains(row, kNotDerived);
  });
  return rows;
}

void PrintTo(const WrongCase &c, std::ostream *absl_nonnull out) {
  *out << c.was << " -> " << c.is;
}

constexpr std::string_view kNext =
    "void fuse_retrieve(struct fuse_chan *fch) {";

void ExpectRefused(const WrongCase &c) {
  std::string code = With({{c.was, c.is}});
  if (!c.added.empty()) {
    ASSERT_THAT(code, HasSubstr(kNext));
    code = absl::StrReplaceAll(code,
                               {{kNext, absl::StrCat(c.added, "\n", kNext)}});
  }
  std::string caller(kIomapCaller);
  if (!c.caller_was.empty()) {
    ASSERT_THAT(caller, HasSubstr(c.caller_was));
    caller = absl::StrReplaceAll(caller, {{c.caller_was, c.caller_is}});
  }
  for (std::string_view form : kContainerOf) {
    std::vector<std::string> refused =
        RefusedIn(RowsWithCounted(code, form, caller));
    if (c.where.empty()) {
      EXPECT_THAT(refused, IsEmpty())
          << c.was << " -> " << c.is << c.added << " " << form;
    } else {
      EXPECT_THAT(refused,
                  Contains(HasSubstr(absl::StrCat(
                      "k ", c.where, " not derived: request `end`: ",
                      c.reason))))
          << c.was << " -> " << c.is << c.added;
    }
  }
}

// Each case is a test of its own, so that the shards of BUILD.bazel share them.
class WrongCaseTest : public ::testing::TestWithParam<WrongCase> {};

// It is refused at the right place and for the right reason, or not at all.
// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(WrongCaseTest, IsRefused) { ExpectRefused(GetParam()); }

// Direct funnels (6.14-7.1.13) and thin req.c wrappers above dev.c's
// fuse_chan_send* (7.2+) derive every expected end row with no refusals.
TEST(EndOnceTest, DerivesEndRowsForDirectAndWrappedFunnels) {
  EXPECT_THAT(
      RowsWithCounted(kDev),
      UnorderedElementsAre(
          "k end fs/fuse/dev.c:fuse_request_end | at most once, by atomic "
          "FR_FINISHED",
          "k end fs/fuse/dev.c:__fuse_simple_request | at most once; may run "
          "when it returns an error",
          "k end fs/fuse/dev.c:fuse_simple_background | at most once; never "
          "when it fails",
          "k end fs/fuse/dev.c:fuse_simple_notify_reply | at most once; never "
          "when it fails"));
  // Without a `counted` proof for fuse_file.count, fuse_file_put's synchronous
  // branch cannot assume exclusive ownership of ff->args.
  EXPECT_THAT(
      RowsOf(kDev),
      Contains(HasSubstr(
          "k fs/fuse/file.c:fuse_file_put not derived: request `end`: "
          "sets end on object after async send")));
  EXPECT_THAT(
      RowsWithCounted(With(
          {{"(1U << ___GFP_NOFAIL_BIT));", "0); if (!req) return -12;"}})),
      Not(Contains(HasSubstr(kNotDerived))));
  // Direct req->args = args attachment inside a send funnel (Linux 6.14 style),
  // plus kzalloc_obj for struct fuse_req (Linux 7.0 style) and positive if.
  EXPECT_THAT(
      RowsWithCounted(With({
          {"  struct fuse_req *req = kmem_cache_alloc_noprof(\n"
           "      fch->cache, flags | +(1U << ___GFP_ZERO_BIT));",
           "  struct fuse_req *req = kzalloc_obj(struct fuse_req, flags);"},
          {"  if (!fuse_request_queue_background(req)) {\n"
           "    fuse_put_request(req);\n"
           "    return -107;\n"
           "  }\n"
           "  return 0;",
           "  if (fuse_request_queue_background(req)) return 0;\n"
           "  fuse_put_request(req);\n"
           "  return -107;"},
          {"  fuse_args_to_req(req, args);\n"
           "  fuse_send_one(&fch->iq, req);",
           "  req->args = args;\n"
           "  if (args->end) __set_bit(FR_ASYNC, &req->flags);\n"
           "  (&fch->iq)->ops->send_req(&fch->iq, req);"},
      })),
      Not(Contains(HasSubstr(kNotDerived))));
  std::string code = absl::StrCat(
      With({{"long __fuse_simple_request(", "long fuse_chan_send("},
            {"return __fuse_simple_request(", "return fuse_chan_send("},
            {"int fuse_simple_background(", "int fuse_chan_send_bg("},
            {"int fuse_simple_notify_reply(",
             "int fuse_chan_send_notify_reply("},
            {"fuse_simple_background(ff->fch, args, 0)",
             "fuse_chan_send_bg(ff->fch, args, 0)"},
            {"fuse_simple_background(fch, &ia->args, 0)",
             "fuse_chan_send_bg(fch, &ia->args, 0)"},
            {"fuse_simple_background(fch, &wpa->ia.args, 0)",
             "fuse_chan_send_bg(fch, &wpa->ia.args, 0)"},
            {"fuse_simple_notify_reply(fch, &ia->args)",
             "fuse_chan_send_notify_reply(fch, &ia->args)"},
            {"req->args = args;",
             "if (ask()) req->args = (void *)0; req->args = args;"}}),
      R"(
# 1 "fs/fuse/req.c"
static int fuse_req_check(void) { return ask(); }
int fuse_simple_background(struct fuse_chan *fch, struct fuse_args *args,
                           unsigned gfp) {
  if (fuse_req_check()) return -75;
  return fuse_chan_send_bg(fch, args, gfp);
}
int fuse_simple_notify_reply(struct fuse_chan *fch, struct fuse_args *args) {
  if (ask()) return -75;
  int err = fuse_chan_send_notify_reply(fch, args);
  int x = 0;
  x = 1;
  (void)x;
  return err;
}
long __fuse_simple_request(struct fuse_chan *fch, struct fuse_args *args) {
  if (ask()) return -75;
  return fuse_chan_send(fch, args);
}
)");
  EXPECT_THAT(
      RowsWithCounted(code),
      IsSupersetOf({
          std::string("k end fs/fuse/dev.c:fuse_request_end | at most once, "
                      "by atomic FR_FINISHED"),
          std::string("k end fs/fuse/dev.c:fuse_chan_send_bg | at most once; "
                      "never when it fails"),
          std::string("k end fs/fuse/req.c:fuse_simple_background | at most "
                      "once; never when it fails"),
          std::string("k end fs/fuse/req.c:fuse_simple_notify_reply | at most "
                      "once; never when it fails"),
          std::string("k end fs/fuse/req.c:__fuse_simple_request | at most "
                      "once; may run when it returns an error"),
      }));
  EXPECT_THAT(RowsWithCounted(code), Not(Contains(HasSubstr(kNotDerived))));
  // A req.c wrapper that returns an error after fuse_chan_send_bg succeeded
  // is classified as may run when it returns an error.
  std::string bad_wrapper = absl::StrReplaceAll(
      code, {{"return fuse_chan_send_bg(fch, args, gfp);",
              "int err = fuse_chan_send_bg(fch, args, gfp);"
              " return err ? err : (ask() ? -5 : 0);"}});
  EXPECT_THAT(
      RowsWithCounted(bad_wrapper),
      Contains(HasSubstr("k end fs/fuse/req.c:fuse_simple_background | "
                         "at most once; may run when it returns an error")));
  // A req.c wrapper calling an unverified primary funnel is refused.
  std::string broken_owner = absl::StrReplaceAll(
      code, {{"fuse_args_to_req(req, args);\n"
              "  if (!fuse_request_queue_background(req)) {",
              "fuse_args_to_req(req, args);\n"
              "  fuse_request_queue_background(req);\n"
              "  if (!fuse_request_queue_background(req)) {"}});
  EXPECT_THAT(
      RowsWithCounted(broken_owner),
      Contains(HasSubstr("k fs/fuse/dev.c:fuse_request_queue_background not "
                         "derived: request `end`: may send more than once")));
  // A req.c wrapper calling the primary funnel twice is refused.
  std::string double_wrapper = absl::StrReplaceAll(
      code, {{"return fuse_chan_send_bg(fch, args, gfp);",
              "fuse_chan_send_bg(fch, args, gfp);"
              " return fuse_chan_send_bg(fch, args, gfp);"}});
  EXPECT_THAT(
      RowsWithCounted(double_wrapper),
      Contains(HasSubstr("k fs/fuse/dev.c:fuse_args_to_req not derived: "
                         "request `end`: may send more than once")));
}

// Wrong fixtures where `end` may run twice: every one must be refused at the
// right place and for the right reason.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    EndMayRunTwice, WrongCaseTest,
    ::testing::ValuesIn(std::vector<WrongCase>{
           // A request that may have FR_FINISHED from the start is waited for
           // in vain.
           {.was = "fch->cache, flags | +(1U << ___GFP_ZERO_BIT));",
            .is = "fch->cache, flags | (ask() ? (1U << ___GFP_ZERO_BIT) : 0));",
            .where = "fs/fuse/file.c:fuse_kill_sb",
            .reason = "loses arguments of its stack that a request points to"},
           // Assigning fuse_req.args on a call result rather than a variable.
           {.was = "  fuse_args_to_req(req, args);\n"
                   "  fuse_send_one(&fch->iq, req);",
            .is = "  fuse_get_req(fch, 0)->args = args;\n"
                  "  fuse_args_to_req(req, args);\n"
                  "  fuse_send_one(&fch->iq, req);",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           // Helper that attaches args is not only called by name.
           {.was = "  fuse_args_to_req(req, args);\n"
                   "  fuse_send_one(&fch->iq, req);",
            .is = "  look(&fuse_args_to_req);\n"
                  "  fuse_args_to_req(req, args);\n"
                  "  fuse_send_one(&fch->iq, req);",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_alias_unk2(struct fuse_io_args *ia,\n"
                  "                    struct fuse_chan *fch) {\n"
                  "  fuse_ro_and_send(ia, id_ia(ia), fch);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           // Non-fresh req allocator that leaks req via non-local store.
           {.was = "  fuse_request_init(fch, req);\n  return req;",
            .is = "  fuse_request_init(fch, req);\n"
                  "  list_add_tail(&req->list, &fch->bg_queue);\n"
                  "  return req;",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_merge_uninit(struct fuse_chan *fch) {\n"
                  "  struct fuse_io_args *ia;\n"
                  "  if (ask()) ia = fuse_io_alloc();\n"
                  "  fuse_simple_request(fch, &ia->args);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "const struct iomap_read_ops *bad_ret_iomap_ops(void) {\n"
                  "  return &fuse_iomap_read_ops;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "sets end on object after async send"},
           {.was = "  fuse_request_init(fch, req);\n  return req;",
            .is = "  fuse_request_init(fch, req);\n"
                  "  if (ask()) fch->iq.ops->send_req(&fch->iq, req);\n"
                  "  return req;",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.was = "static struct fuse_req *fuse_request_alloc(struct fuse_chan *fch,\n"
                   "                                           unsigned flags) {\n"
                   "  struct fuse_req *req = kmem_cache_alloc_noprof(\n"
                   "      fch->cache, flags | +(1U << ___GFP_ZERO_BIT));\n"
                   "  if (!req) return (void *)0;\n"
                   "  fuse_request_init(fch, req);\n"
                   "  return req;\n"
                   "}",
            .is = "static void fuse_dev_queue_req(struct fuse_iqueue *fiq,\n"
                  "                               struct fuse_req *req);\n"
                  "static struct fuse_req *fuse_request_alloc(struct fuse_chan *fch,\n"
                  "                                           unsigned flags) {\n"
                  "  struct fuse_req *req = kmem_cache_alloc_noprof(\n"
                  "      fch->cache, flags | +(1U << ___GFP_ZERO_BIT));\n"
                  "  if (!req) return (void *)0;\n"
                  "  fuse_request_init(fch, req);\n"
                  "  if (ask()) fuse_dev_queue_req(&fch->iq, req);\n"
                  "  return req;\n"
                  "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           // Two calls to end in fuse_request_end.
           {.was = "req->args->end(req->args, req->out.error);",
            .is = "req->args->end(req->args, req->out.error);"
                  " req->args->end(req->args, req->out.error);",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "may call end more than once"},
           // A loop calling end in fuse_request_end.
           {.was = "req->args->end(req->args, req->out.error);",
            .is = "while (ask()) req->args->end(req->args, req->out.error);",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "may call end more than once"},
           // Another bit everywhere leaves FR_FINISHED unused.
           {.was = "(FR_FINISHED, &req->flags)",
            .is = "(FR_ABORTED, &req->flags)",
            .where = "fs/fuse",
            .reason = "FR_FINISHED is not used"},
           // Non-atomic __test_and_set_bit instead of atomic test_and_set_bit.
           {.was = "test_and_set_bit(FR_FINISHED, &req->flags)",
            .is = "__test_and_set_bit(FR_FINISHED, &req->flags)",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "calls end without atomic FR_FINISHED gate"},
           // Non-atomic test_bit + set_bit (TOCTOU race across CPUs).
           {.was = "if (test_and_set_bit(FR_FINISHED, &req->flags))\n"
                   "    goto put_request;",
            .is = "if (test_bit(FR_FINISHED, &req->flags)) goto put_request;"
                  " set_bit(FR_FINISHED, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "calls end without atomic FR_FINISHED gate"},
           // Ignores the return value of test_and_set_bit.
           {.was = "if (test_and_set_bit(FR_FINISHED, &req->flags))\n"
                   "    goto put_request;",
            .is = "test_and_set_bit(FR_FINISHED, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "calls end without atomic FR_FINISHED gate"},
           // Another function clears FR_FINISHED.
           {.was = "clear_bit(FR_PENDING, &req->flags);",
            .is = "clear_bit(FR_PENDING, &req->flags);"
                  " clear_bit(FR_FINISHED, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_dev_queue_req",
            .reason = "it clears FR_FINISHED"},
           // Another enum constant with FR_FINISHED's bit number is cleared
           // (in a function read before FR_FINISHED itself is seen).
           {.was = "if (test_bit(FR_WAITING, &req->flags)) "
                   "__clear_bit(FR_WAITING, &req->flags);",
            .is = "enum { FR_DONE_ALIAS = FR_FINISHED };"
                  " if (test_bit(FR_WAITING, &req->flags))"
                  " __clear_bit(FR_WAITING, &req->flags);"
                  " clear_bit(FR_DONE_ALIAS, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_put_request",
            .reason = "it clears FR_FINISHED"},
           // Another function wipes struct fuse_req with memset.
           {.was = "clear_bit(FR_PENDING, &req->flags);",
            .is = "memset(req, 0, sizeof(*req));",
            .where = "fs/fuse/dev.c:fuse_dev_queue_req",
            .reason = "memsets a request that others may have"},
           // Another function frees req before calling end.
           {.was = "if (test_bit(FR_ASYNC, &req->flags))\n"
                   "    req->args->end(req->args, req->out.error);\n"
                   "put_request:\n"
                   "  fuse_put_request(req);",
            .is = "fuse_put_request(req);\n"
                  "  if (test_bit(FR_ASYNC, &req->flags))\n"
                  "    req->args->end(req->args, req->out.error);\n"
                  "put_request:\n"
                  "  return;",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "calls end after freeing fuse_req"},
           // Another function calls args->end directly without FR_FINISHED.
           {.was = "fuse_request_end(req);",
            .is = "if (req->args->end) req->args->end(req->args, -107);",
            .where = "fs/fuse/dev.c:fuse_dev_queue_req",
            .reason = "calls end without atomic FR_FINISHED gate"},
           // Sending allocates and queues two fuse_reqs for one fuse_args.
           {.was = "if (!fuse_request_queue_background(req)) {",
            .is = "struct fuse_req *req2 = fuse_get_req(fch, 1);"
                  " if (!IS_ERR(req2)) { fuse_args_to_req(req2, args);"
                  " fuse_request_queue_background(req2); }"
                  " if (!fuse_request_queue_background(req)) {",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           // Sending attaches req->args (rather than the followed args) to a
           // second fuse_req and queues both.
           {.was = "if (!fuse_request_queue_background(req)) {",
            .is = "struct fuse_req *req2 = fuse_get_req(fch, 1);"
                  " if (!IS_ERR(req2)) { fuse_args_to_req(req2, req->args);"
                  " fuse_request_queue_background(req2); }"
                  " if (!fuse_request_queue_background(req)) {",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           // Sending attaches an unknown non-null fuse_args pointer to a
           // request (which may alias the followed args).
           {.was = "if (!fuse_request_queue_background(req)) {",
            .is = "static struct fuse_args *other_args;"
                  " struct fuse_req *req2 = fuse_get_req(fch, 1);"
                  " if (!IS_ERR(req2)) { fuse_args_to_req(req2, other_args);"
                  " fuse_request_queue_background(req2); }"
                  " if (!fuse_request_queue_background(req)) {",
            .where = "fs/fuse/dev.c:fuse_simple_background",
            .reason = "static local variable of tracked type"},
           // Sending stores the followed args in a non-local place.
           {.was = "fuse_args_to_req(req, args);\n"
                   "  if (!fuse_request_queue_background(req)) {",
            .is = "static struct fuse_args *saved_args; saved_args = args;\n"
                  "  fuse_args_to_req(req, args);\n"
                  "  if (!fuse_request_queue_background(req)) {",
            .where = "fs/fuse/dev.c:fuse_simple_background",
            .reason = "static local variable of tracked type"},
           // Sending gives the followed args to an unfollowed function.
           {.was = "fuse_args_to_req(req, args);\n"
                   "  if (!fuse_request_queue_background(req)) {",
            .is = "look(args);\n"
                  "  fuse_args_to_req(req, args);\n"
                  "  if (!fuse_request_queue_background(req)) {",
            .where = "fs/fuse/dev.c:fuse_simple_background",
            .reason = "gives an object, or an address in one, to look"},
           // Sending queues req AND calls args->end directly.
           {.was = "  return 0;\n}\nint fuse_simple_notify_reply",
            .is = "  if (args->end) args->end(args, 0);\n"
                  "  return 0;\n}\nint fuse_simple_notify_reply",
            .where = "fs/fuse/dev.c:fuse_simple_background",
            .reason = "calls end without a known fuse_req"},
           // Calling end on a different offset of the same request base.
           {.was = "    req->args->end(req->args, req->out.error);",
            .is = "    (req + 1)->args->end((req + 1)->args, req->out.error);",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "calls end without a known fuse_req"},
           // Attaching a non-zero offset of args (args + 1).
           {.was = "req->args = args;",
            .is = "req->args = args + 1;",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "disallowed binary operator on tracked object"},
           // Reusing a non-fresh fuse_req from shared memory.
           {.was = "req = fuse_get_req(fch, 1);",
            .is = "req = (struct fuse_req *)fch->bg_queue.next;",
            .where = "fs/fuse/dev.c:fuse_simple_background",
            .reason = "disallowed pointer cast on tracked type"},
           // Attaching arguments to a request after it escaped.
           {.was = "  fuse_args_to_req(req, args);\n"
                   "  if (!fuse_request_queue_background(req)) {",
            .is = "  list_add_tail(&req->list, &fch->bg_queue);\n"
                  "  fuse_args_to_req(req, args);\n"
                  "  if (!fuse_request_queue_background(req)) {",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           // Gating two different offsets of the same request base.
           {.was = "  if (test_and_set_bit(FR_FINISHED, &req->flags))\n"
                   "    goto put_request;",
            .is = "  if (test_and_set_bit(FR_FINISHED, &req->flags))\n"
                  "    goto put_request;\n"
                  "  if (test_and_set_bit(FR_FINISHED, &(req + 1)->flags))\n"
                  "    goto put_request;",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "direct access to fuse_req.flags"},
           // Calling end on arguments not loaded from a request.
           {.was = "    req->args->end(req->args, req->out.error);",
            .is = "    { struct fuse_args a = {}; a.end(&a, 0); }",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "calls end without a known fuse_req"},
           // Freeing req with kfree before calling end.
           {.was = "  if (test_bit(FR_ASYNC, &req->flags))\n"
                   "    req->args->end(req->args, req->out.error);",
            .is = "  kfree(req);\n"
                  "  if (test_bit(FR_ASYNC, &req->flags))\n"
                  "    req->args->end(req->args, req->out.error);",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "calls end after freeing fuse_req"},
           // Inline assembly receiving followed args in a send funnel.
           {.was = "  fuse_args_to_req(req, args);\n"
                   "  if (!fuse_request_queue_background(req)) {",
            .is = "  __asm__ volatile(\"\" : : \"r\"(args));\n"
                  "  fuse_args_to_req(req, args);\n"
                  "  if (!fuse_request_queue_background(req)) {",
            .where = "fs/fuse/dev.c:fuse_simple_background",
            .reason = "inline assembly on tracked object"},
           // Recursive fuse_request_end is refused with its function name.
           {.was = "put_request:\n  fuse_put_request(req);",
            .is = "put_request:\n  if (ask()) fuse_request_end(req);\n"
                  "  fuse_put_request(req);",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "may call end more than once"},
           // Negating GFP_ZERO in kmem_cache_alloc does not zero ia, whose
           // end may then be anything.
           {.was = "return kzalloc_obj(struct fuse_io_args, 0);",
            .is = "return kmem_cache_alloc_noprof((void *)0,"
                  " ~(1U << ___GFP_ZERO_BIT));",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_request"},
           // Masking GFP_ZERO with & in kmem_cache_alloc does not zero-alloc.
           {.was = "return kzalloc_obj(struct fuse_io_args, 0);",
            .is = "return kmem_cache_alloc_noprof((void *)0,"
                  " ask() & (1U << ___GFP_ZERO_BIT));",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_request"},
           // Calling end via a helper from fuse_request_end.
           {.was = "void fuse_request_end(struct fuse_req *req) {\n"
                   "  if (test_and_set_bit(FR_FINISHED, &req->flags))\n"
                   "    goto put_request;",
            .is = "static void call_end_helper(struct fuse_req *req) {\n"
                  "  req->args->end(req->args, req->out.error);\n"
                  "}\n"
                  "void fuse_request_end(struct fuse_req *req) {\n"
                  "  if (ask()) call_end_helper(req);\n"
                  "  if (test_and_set_bit(FR_FINISHED, &req->flags))\n"
                  "    goto put_request;",
            .where = "fs/fuse/dev.c:call_end_helper",
            .reason = "calls end without atomic FR_FINISHED gate"},
           // Attaching args to (req + 1)->args (wrong byte offset).
           {.was = "req->args = args;",
            .is = "struct fuse_req *r1 = req + 1; r1->args = args;",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "disallowed binary operator on tracked object"},
           // Calling end on an external non-request fuse_args pointer.
           {.was = "    req->args->end(req->args, req->out.error);",
            .is = "    { struct fuse_args *ext_a(void);"
                  " struct fuse_args *p = ext_a(); p->end(p, 0); }",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "gives an object, or an address in one, to ext_a"},
           // Storing followed args into a local array at an unknown index.
           {.was = "  fuse_args_to_req(req, args);\n"
                   "  if (!fuse_request_queue_background(req)) {",
            .is = "  struct fuse_args *arr[2]; int i = ask() & 1;\n"
                  "  arr[i] = args;\n"
                  "  fuse_args_to_req(req, args);\n"
                  "  if (!fuse_request_queue_background(req)) {",
            .where = "fs/fuse/dev.c:fuse_simple_background",
            .reason = "unsupported C form ArraySubscriptExpr on tracked object"},
       }));

// What looks like the wrong cases, and breaks nothing: nothing is refused.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    NotWrong, WrongCaseTest,
    ::testing::ValuesIn(std::vector<WrongCase>{
           // No path here leads to it with arguments that are sent, and one
           // that did would be followed through it.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void ext_arm_args(struct fuse_args *a) {\n"
            "  a->end = fuse_read_end;\n"
            "}\n"
            "void fuse_retrieve(struct fuse_chan *fch) {"},
           // Who is called by its address is followed for any file.
           {.was = "  if (ask()) fuse_simple_request(fch, &z);",
            .is = "  look(&fuse_file_put);\n"
            "  if (ask()) fuse_simple_request(fch, &z);"},
           // Arguments with an end that nobody has sent.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "typedef struct { struct fuse_args a; } anon_args_t;\n"
            "anon_args_t *make_anon(void) {\n"
            "  anon_args_t *p = kzalloc_noprof(sizeof(*p), 0);\n"
            "  if (p) p->a.end = fuse_read_end;\n"
            "  return p;\n"
            "}\n"
            "void fuse_retrieve(struct fuse_chan *fch) {"},
           // A file that is lost after its last reference is sent once.
           {.was = "    kfree(ff);\n  }\n}",
            .is = "    if (ask()) kfree(ff);\n  }\n}"},
           // The arguments of a file that others have: with no end, before and
           // after, and not sent before its last reference.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void zero_args(struct fuse_file *ff) {\n"
            "  struct fuse_release_args *ra = &ff->args->release_args;\n"
            "  memset(ra, 0, sizeof(*ra));\n"
            "}\n"
            "void fuse_retrieve(struct fuse_chan *fch) {"},
           // A number.
           {.was = "clear_bit(FR_PENDING, &req->flags);",
            .is = "size_t o = __builtin_offsetof(struct fuse_req, flags);"
            " (void)o; clear_bit(FR_PENDING, &req->flags);"},
           // The request that has the arguments is lost, and never sent.
           {.was = "  fuse_args_to_req(req, args);\n"
            "  fuse_send_one(&fch->iq, req);",
            .is = "  fuse_args_to_req(fuse_get_req(fch, 0), args);\n"
            "  fuse_send_one(&fch->iq, req);"},
           // One of two is freed, whichever that is.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "static void free_two(struct fuse_io_args *a,\n"
            "                     struct fuse_io_args *b) {\n"
            "  if (a) {} kfree(b);\n"
            "}\n"
            "void same_twice(void) {\n"
            "  struct fuse_io_args *ia = fuse_io_alloc();\n"
            "  if (ia) free_two(ia, ia);\n"
            "}\n"
            "void fuse_retrieve(struct fuse_chan *fch) {"},
           // What a ?: gives is only asked for.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void either(struct fuse_io_args *ia) {\n"
            "  struct fuse_args *p = ask() ? &ia->args : (void *)0;\n"
            "  if (p) {}\n"
            "}\n"
            "void fuse_retrieve(struct fuse_chan *fch) {"},
           // A path that loads through null ends there.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void send_null(struct fuse_chan *fch) {\n"
            "  __fuse_simple_request(fch, (void *)0);\n"
            "}\n"
            "void fuse_retrieve(struct fuse_chan *fch) {"},
           // Who compares an address calls nobody.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "int asks(void) { return !fuse_request_end; }\n"
            "void fuse_retrieve(struct fuse_chan *fch) {"},
           // A table on the stack whose functions the path knows.
           {.was = "  struct iomap_read_folio_ctx ctx = {\n"
            "    .ops = &fuse_iomap_read_ops,\n"
            "    .read_ctx = &data,\n"
            "  };",
            .is = "  struct iomap_read_ops rt_ops = {};\n"
            "  rt_ops.read_folio_range = fuse_iomap_read_folio_range;\n"
            "  rt_ops.submit_read = fuse_iomap_read_submit;\n"
            "  struct iomap_read_folio_ctx ctx = {\n"
            "    .ops = &rt_ops,\n"
            "    .read_ctx = &data,\n"
            "  };"},
           {.was = "  if (ask()) {\n    iomap_readahead(&ctx);",
            .is = "  (void)fuse_iomap_read_ops.flags;\n"
            "  if (ask()) {\n    iomap_readahead(&ctx);"},
           // The path knows what the local is.
           {.was = "    ia->args.end = fuse_read_end;\n"
            "    err = fuse_simple_background(fch, &ia->args, 0);",
            .is = "    void (*fn)(struct fuse_args *, int) = fuse_read_end;\n"
            "    ia->args.end = fn;\n"
            "    err = fuse_simple_background(fch, &ia->args, 0);"},
       }));

// Who has the last reference to a file waits for what it sends.
constexpr std::string_view kPutsSync = R"(void put_sync(struct fuse_file *ff) {
  struct fuse_args *args = &ff->args->release_args.args;
  struct fuse_chan *fch = ff->fch;
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (IS_ERR(req)) return;
  if (!refcount_dec_and_test(&ff->count)) return;
  args = &ff->args->release_args.args;
  fuse_args_to_req(req, args);
  refcount_inc(&req->count);
  fuse_send_one(&fch->iq, req);
  if (!req->args->abort_on_kill)
    while (!test_bit(FR_FINISHED, &req->flags)) ask();
  fuse_put_request(req);
  kfree(args);
})";

const std::string &PutsSyncAndFills() {
  static const absl::NoDestructor<std::string> kCode(absl::StrCat(kPutsSync, R"(
void fills(struct folio **folios, struct folio *folio, int *n) {
  folios[1] = folio;
  n[1] = 1;
})"));
  return *kCode;
}

// Code that does nothing to what is sent, in the shapes that C has for it. A
// path that took one of them for more would refuse it.
constexpr std::string_view kConditions = R"(
struct folio_ops { int (*ask_of)(struct folio *folio); };
unsigned long most;
extern _Bool flags_of[2];
int conditions(struct folio *folio, struct folio **folios, int n,
               struct folio_ops *ops, struct fuse_io_args *ia,
               struct fuse_io_args *to) {
  typedef int here;
  static struct folio still = { 1 };
  struct folio a, b = { 2 }, c = { 3 }, d = { 4 };
  here sum = still.idx + b.idx;
  unsigned long least = n, other = ask_size(), known = ask_size();
  unsigned char small = 1;
  look(&known);
  look(&small);
  a.idx = c.idx + d.idx;
  struct { struct { int x; } in; } from = { { 1 } }, into;
  __typeof__(into.in) *in = &into.in;
  *in = from.in;
  *(_Bool *)&a = 1;
  *(char *)&a = 1;
  if (folio) sum++;
  if ((const struct folio *)folio) sum++;
  if ((long)n) sum++;
  if ((char)n) sum++;
  if (ops->ask_of(folio)) sum++;
  if (flags_of[1]) sum++;
  if (folios[1]) sum++;
  if (most < other) sum++;
  if (least < most) sum++;
  if (ask_size() < least) sum++;
  if (n < sum) sum++;
  if (least < other) sum++;
  if (known < most) sum++;
  if (most < known) sum++;
  if (known < other) sum++;
  if (flags_of[0] && n) sum++;
  sum += flags_of[0] && n;
  sum += flags_of[0] && n && folio;
  if (ia->done) sum++;
  if (n == sum) sum++;
  if (0 == n) sum++;
  if (((unsigned long)folio & 1) == 0) sum++;
  if (((char)(ask() ? -512 : -4)) < 0) sum++;
  sum += ({ ask(); while (ask()) sum++; sum; });
  ({ if (ask()) sum++; });
  switch (n) {
    case 1: sum = 2; break;
    case 2: sum = 3; break;
    case 3: sum = 4; break;
  }
  to->next = ia;
  if (!to->next) sum++;
  return (ask(), ask()) && sum + a.idx;
})";

// Arguments with two links, found by `a.list`, and sent after `takes`.
std::string_view TakesByLink(std::string_view takes) {
  // The cases hold views of them.
  static absl::NoDestructor<std::deque<std::string>> codes;
  return codes->emplace_back(absl::StrCat(
      "struct link { struct list_head list; };\n"
      "struct linked { struct fuse_io_args ia; struct link a, b; };\n"
      "void list_del_rcu(struct list_head *entry);\n"
      "void takes(struct fuse_chan *fch, struct list_head *h) {\n"
      "  struct linked *a = list_first_entry_or_null(h, struct linked, "
      "a.list);\n"
      "  if (!a) return;\n  ",
      takes,
      "\n  a->ia.args.end = fuse_release_end;\n"
      "  fuse_simple_background(fch, &a->ia.args, 0);\n"
      "}"));
}

constexpr std::string_view kCalls = R"(
struct polled {
  struct fuse_io_args *ia;
  struct rb_node node;
  refcount_t refs;
  unsigned long *at;
};
static int plain(int n) { return n + 1; }
static void say(const char *what, ...) { (void)what; }
static struct folio by_value(struct folio folio) { folio.idx++; return folio; }
static void apply(int (*f)(int)) { f(1); }
void give_plain(int (*f)(int));
void give_trace(void (*f)(const struct fuse_req *, int));
static void counts(unsigned long *n) { ++*n; }
static int has_args(void) {
  struct fuse_args args = {};
  args.force = 1;
  return 1;
}
static int first(struct folio folio) {
  struct fuse_args args = {};
  return folio.idx + args.opcode;
}
TRACE_EVENT(fuse_count, (const struct fuse_req *req, int *n))
static long error_of(struct fuse_chan *fch) {
  struct fuse_req *req = fuse_get_req(fch, 0);
  long err = PTR_ERR_OR_ZERO(req);
  if (!err) fuse_put_request(req);
  return err;
}
extern refcount_t of_all;
void calls(struct fuse_chan *fch, struct rb_node *node, refcount_t *refs,
           struct folio *folio, struct folio f, int *idx, unsigned long *bits) {
  int (*named)(int) = plain;
  struct polled *by_node = container_of(node, struct polled, node);
  struct polled *by_count = container_of(refs, struct polled, refs);
  struct folio *by_idx = container_of(idx, struct folio, idx);
  if (by_node->ia && by_count->ia) say("%d", by_idx->idx, folio);
  apply(named);
  unsigned long size = 1;
  counts(&size);
  if (has_args()) ask();
  first(f);
  give_plain(plain);
  give_trace(trace_fuse_request_send);
  trace_fuse_count((void *)0, idx);
  if (put_ref(refs)) ask();
  if (ask_two(1, bits)) ask();
  apply(plain);
  f = by_value(f);
  error_of(fch);
  if (IS_ERR(folio) || IS_ERR((void *)0)) ask();
  if (refcount_dec_and_test(&of_all) || refcount_dec_and_test(refs)) ask();
  if (test_bit(FR_FINISHED, bits)) ask();
  unsigned long word = 0, *at = &word;
  by_node->at = &word;
  if (test_bit(FR_FINISHED, &word) || test_bit(FR_FINISHED, at)) ask();
  if (test_bit(FR_FINISHED, by_node->at)) ask();
  kmem_cache_free(fch->cache, folio);
  rb_erase(node, (void *)0);
  rb_erase(&by_node->node, (void *)0);
  asm volatile("" : : "r"(-f.idx), "i"(FR_SENT));
}
static void __attribute__((used)) by_the_assembler(void) { ask(); })";

constexpr std::string_view kWrites = R"(
typedef struct { int of; } unnamed_t;
void writes(struct fuse_io_args *ia, struct folio **folios, unnamed_t *to,
            char *bytes, int *numbers, const unsigned *from, void *at) {
  struct fuse_args args = {};
  struct fuse_io_args *two = fuse_io_alloc();
  unsigned *number = at;
  const unsigned *read = at;
  int room[4];
  args.force = 0;
  args.noreply = ask();
  to[1] = to[0];
  bytes[1] = 1;
  numbers[1]++;
  number[1] = from[1] + read[1];
  memset(room, 0, sizeof(room));
  if (!two) return;
  two->next = two;
  ia->next = two;
})";

// What is added before fuse_retrieve, and what is refused of it.
struct AddedCode {
  std::string_view code;
  std::string_view where = {};  // empty where nothing is
  std::string_view reason = {};
};

void PrintTo(const AddedCode &c, std::ostream *absl_nonnull out) { *out << c.code; }

class AddedCodeTest : public ::testing::TestWithParam<AddedCode> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(AddedCodeTest, IsFollowed) {
  const AddedCode &c = GetParam();
  ExpectRefused({.was = kNext,
                 .is = kNext,
                 .where = c.where,
                 .reason = c.reason,
                 .added = c.code});
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Added, AddedCodeTest,
    ::testing::ValuesIn(std::vector<AddedCode>{
           // As fuse_dev_end_requests.
           {.code = R"(void ends_all(struct list_head *head) {
  while (!list_empty(head)) {
    struct fuse_req *req = list_first_entry(head, struct fuse_req, list);
    list_del_init(&req->list);
    fuse_request_end(req);
  }
})"},
           // container_of since 7.3, which has no local.
           {.code = R"(void of_the_arguments(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  struct fuse_io_args *same = ({
    _Static_assert(1, "the types match");
    (struct fuse_io_args *)((void *)(&ia->args) -
                            __builtin_offsetof(struct fuse_io_args, args));
  });
  if (!fuse_simple_background(fch, &ia->args, 0)) return;
  kfree(same);
})"},
           {.code = R"(void of_what_is_sent(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  struct fuse_io_args *same = ({
    _Static_assert(1, "the types match");
    (struct fuse_io_args *)((void *)(&ia->args) -
                            __builtin_offsetof(struct fuse_io_args, args));
  });
  ia->args.end = fuse_read_end;
  if (fuse_simple_background(fch, &ia->args, 0)) return;
  kfree(same);
})",
            .where = "fs/fuse/file.c:of_what_is_sent",
            .reason = "frees object after async send"},
           {.code = R"(static void let_go(int *held) { *held = 0; }
void holds(void) {
  int held __attribute__((cleanup(let_go))) = 1;
  struct fuse_io_args *ia = fuse_io_alloc();
  if (ia && held) kfree(ia);
})"},
           {.code = R"(void error_of_null(void) {
  struct fuse_io_args *ia = (void *)0;
  look((void *)PTR_ERR(ia));
})"},
           {.code = R"(void keeps_in(struct fuse_writepage_args *wpa, struct list_head *h) {
  keep_in(&wpa->list, h);
})",
            .where = "fs/fuse/file.c:keeps_in",
            .reason = "puts arguments in a list that may be sent already"},
           {.code = R"(void own_links(struct fuse_chan *fch, struct list_head *h) {
  struct list_head to = { &to, &to };
  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);
  if (!wpa) return;
  wpa->list.next = h;
  wpa->list.prev = h;
  kfree(wpa);
})"},
           {.code = R"(void heads_list(struct fuse_chan *fch) {
  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);
  struct fuse_writepage_args *two = fuse_writepage_args_setup(fch);
  if (!wpa || !two) return;
  struct list_head to = { &to, &to };
  list_add_tail(&two->list, &wpa->list);
  struct fuse_writepage_args *three = fuse_writepage_args_setup(fch);
  if (three) list_add_tail(&three->list, &to);
})"},
           {.code = R"(void keeps_request(struct fuse_ring_ent *ent, struct list_head *h) {
  keep_in(&ent->list, h);
})"},
           {.code = R"(void frees_known(void) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->tail = give(8);
  kfree(ia->tail);
  kfree(ia);
})"},
           {.code = R"(void from_inner(void) {
  struct fuse_io_args *ia = kzalloc_noprof(sizeof(struct fuse_writepage_args), 0);
  struct fuse_io_args *two = fuse_io_alloc();
  if (!ia || !two) return;
  ia->next = two;
  struct fuse_writepage_args *wpa =
      container_of(ia, struct fuse_writepage_args, ia);
  kfree(wpa->ia.next);
  kfree(wpa);
})"},
           {.code = R"(struct plain { void *p; };
struct with_plain { struct fuse_args args; struct plain a; };
void sets_plain(struct plain *from) {
  struct with_plain *w = kzalloc_noprof(sizeof(*w), 0);
  if (!w) return;
  w->a.p = give(8);
  w->a = *from;
  if (w->a.p) ask();
  kfree(w);
})"},
           {.code = R"(struct opaque_ext *ext_op(void);
struct pair { struct fuse_io_args a, b; };
void sets_both(void) {
  struct pair *p = kzalloc_noprof(sizeof(*p), 0);
  if (!p) return;
  if (p->a.next) ask();
  p->a.next = (void *)0;
  p->a.op = ext_op();
  p->b.op = p->a.op;
  p->a.args.in_args[0].size = sizeof(p->b.n);
  p->a.args.in_args[0].value = &p->b.n;
  p->a.args.in_args[0].value = &p->b.n;
  if (p->a.args.in_args[0].value) ask();
  kfree(p);
})"},
           {.code = R"(static void ends_nothing(struct fuse_args *args, int err) {}
extern void ends_elsewhere(struct fuse_args *args, int err);
void ends_little(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  struct fuse_io_args *two = fuse_io_alloc();
  if (!ia || !two) return;
  ia->args.end = ends_nothing;
  two->args.end = ends_elsewhere;
  fuse_simple_background(fch, &ia->args, 0);
  fuse_simple_background(fch, &two->args, 0);
})"},
           {.code = R"(void sends_own(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.in_args[0].size = sizeof(ia->n);
  ia->args.in_args[0].value = &ia->n;
  ia->args.end = fuse_read_end;
  if (fuse_simple_background(fch, &ia->args, 0)) kfree(ia);
})"},
           {.code = R"(void frees_any(void) {
  struct fuse_io_args *ia = kmalloc_noprof(sizeof(*ia), 0);
  if (!ia) return;
  kfree(ia->tail);
  kfree(ia);
})"},
           {.code = R"(struct pair { struct fuse_io_args a, b; };
void of_a_greater(void) {
  struct fuse_io_args *ia = kzalloc_noprof(sizeof(struct pair), 0);
  if (!ia) return;
  ia->op = (void *)0;
  ia->args.in_args[0].size = sizeof(ia->n);
  ia->args.in_args[0].value = &ia->n;
  struct pair *p = container_of(ia, struct pair, a);
  if (p->a.op) ask();
  kfree(p);
})"},
           // A node that is in no tree has its own address.
           {.code = R"(struct in_tree { struct fuse_args *args; struct rb_node node; };
void clears_node(void) {
  struct in_tree *one = kzalloc_noprof(sizeof(*one), 0);
  if (!one) return;
  one->args = kzalloc_noprof(sizeof(*one->args), 0);
  RB_CLEAR_NODE(&one->node);
  kfree(one->args);
})"},
           {.code = R"(struct in_tree { struct fuse_args *args; struct rb_node node; };
void sets_node(struct rb_node *other) {
  struct in_tree *one = kzalloc_noprof(sizeof(*one), 0);
  if (!one) return;
  one->args = kzalloc_noprof(sizeof(*one->args), 0);
  other->__rb_parent_color = (unsigned long)&one->node;
  kfree(one->args);
})",
            .where = "fs/fuse/file.c:sets_node",
            .reason = "frees arguments that may be sent"},
           {.code = R"(void keeps_new(struct fuse_chan *fch, struct list_head *h) {
  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);
  if (wpa) keep_in(&wpa->list, h);
})"},
           {.code = R"(void of_any_memory(void) {
  struct fuse_file *ff = kmalloc_noprof(sizeof(*ff), 0);
  if (!ff) return;
  if (ff->args) ask();
  kfree(ff);
})"},
           {.code = R"(void send_itself(struct fuse_chan *fch, struct fuse_args *args) {
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (IS_ERR(req)) return;
  if (ask()) {
    fuse_put_request(req);
    return;
  }
  req->args = args;
  fuse_send_one(&fch->iq, req);
})"},
           {.code = R"(void bit_of_size(struct fuse_req *req) {
  if (_test_bit(sizeof(req->flags), &req->flags)) ask();
})",
            .where = "fs/fuse/file.c:bit_of_size",
            .reason = ""},
           {.code = R"(void opens_as(struct fuse_file *ff, struct fuse_file *other) {
  ff->args->open_outarg = other->args->open_outarg;
})"},
           {.code = R"(void memsets_table(struct fuse_iqueue_ops *ops) { memset(ops, 0, sizeof(*ops)); })",
            .where = "fs/fuse/file.c:memsets_table",
            .reason = "disallowed memset on tracked object"},
           {.code = R"(unsigned long copy_from_user(void *to, const void *from, unsigned long n);
static void own_copy(void *to, const void *u, unsigned long n) {
  if (copy_from_user(to, u, n)) return;
}
void by_own_from(struct fuse_req *req, void *to) {
  own_copy(to, &req->out.error, sizeof(req->out.error));
})",
            .where = "fs/fuse/file.c:own_copy",
            .reason = "gives an object, or an address in one, to copy_from_user"},
           {.code = R"(void jumped_over(struct fuse_chan *fch, int n) {
  switch (n) {
    struct fuse_args a;
    case 1:
      a.force = 1;
      fuse_simple_request(fch, &a);
  }
})",
            .where = "fs/fuse/dev.c:fuse_send_one",
            .reason = "may send more than once"},
           {.code = R"(void memsets_array(struct fuse_io_args *ia) { memset(ia->arr, 0, sizeof(ia->arr)); })",
            .where = "fs/fuse/file.c:memsets_array",
            .reason = "disallowed memset on tracked object"},
           {.code = R"(void memsets_file(struct fuse_file *ff) { memset(ff, 0, sizeof(*ff)); })"},
           {.code = R"(void memsets_tail(struct fuse_io_args *ia) { memset(ia->tail, 0, 1); })"},
           {.code = R"(void *casts_error(struct fuse_io_args *ia) { return ERR_CAST(ia); })",
            .where = "fs/fuse/file.c:casts_error",
            .reason = "ERR_CAST may give a tracked object on"},
           {.code = R"(void keeps_and_gives(struct fuse_writepage_args *wpa, struct list_head *h) {
  keep_and_give(&wpa->list, h);
})",
            .where = "fs/fuse/file.c:keeps_and_gives",
            .reason = "gives an object, or an address in one, to keep_and_give"},
           {.code = R"(static void send_alone(struct fuse_chan *fch, struct fuse_args *args) {
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (IS_ERR(req)) return;
  if (ask()) {
    fuse_put_request(req);
    return;
  }
  req->args = args;
  fuse_send_one(&fch->iq, req);
}
void sends_by_it(struct fuse_chan *fch, struct fuse_args *args) {
  send_alone(fch, args);
})"},
           {.code = R"(void flags_sent(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.end = fuse_read_end;
  if (!fuse_simple_background(fch, &ia->args, 0)) ia->args.force = 1;
})",
            .where = "fs/fuse/file.c:flags_sent",
            .reason = "modifies object after async send"},
           {.code = R"(void ends_another(struct fuse_req *one, struct fuse_req *two) {
  if (test_and_set_bit(FR_FINISHED, &one->flags)) return;
  if (two->args && one->args) one->args->end(one->args, 0);
  two->args->end(two->args, 0);
})",
            .where = "fs/fuse/file.c:ends_another",
            .reason = "calls end without atomic FR_FINISHED gate"},
           {.code = R"(static struct fuse_args unknown_args;
void ends_unknown(struct fuse_io_args *ia) {
  ia->n = 1;
  unknown_args.end(&unknown_args, 0);
  ia->n = 2;
})",
            .where = "fs/fuse/file.c:ends_unknown",
            .reason = "calls end without a known fuse_req"},
           {.code = R"(void asks_others_bits(struct fuse_io_args *ia) {
  if (test_bit(FR_FINISHED, (unsigned long *)ia->next)) ask();
})",
            .where = "fs/fuse/file.c:asks_others_bits",
            .reason = "disallowed pointer cast on tracked type"},
           {.code = R"(void lists_twice(struct fuse_chan *fch, struct list_head *h) {
  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);
  if (!wpa) return;
  list_add_tail(&wpa->list, h);
  list_add_tail(&wpa->list, h);
})",
            .where = "fs/fuse/file.c:lists_twice",
            .reason = "puts arguments in a list that may be sent already"},
           {.code = R"(void gives_list(struct fuse_writepage_args *wpa) {
  look(same_list(&wpa->list));
})",
            .where = "fs/fuse/file.c:gives_list",
            .reason = "gives an object, or an address in one, to same_list of include/linux/list.h as struct list_head *(struct list_head *), which kernel_functions.cc does not have; read its source and add a row (it returns an address)"},
           {.code = R"(void gives_to_asm(struct fuse_writepage_args *wpa) { by_asm(&wpa->list); })",
            .where = "fs/fuse/file.c:gives_to_asm",
            .reason = "gives an object, or an address in one, to by_asm of include/linux/list.h as void (struct list_head *), which kernel_functions.cc does not have; read its source and add a row (by_asm gives an address to assembly)"},
           {.code = R"(void gives_flags(struct fuse_req *req,
                 _Bool (*asks)(long, const volatile unsigned long *)) {
  if (asks(0, &req->flags)) ask();
})",
            .where = "fs/fuse/file.c:gives_flags",
            .reason = ""},
           {.code = R"(void bit_of_flags(struct fuse_req *req) {
  if (_test_bit(req->flags, &req->flags)) ask();
})",
            .where = "fs/fuse/file.c:bit_of_flags",
            .reason = ""},
           {.code = R"(void gives_number(struct fuse_io_args *ia) {
  if (_test_bit(0, (const volatile unsigned long *)&ia->n)) ask();
})",
            .where = "fs/fuse/file.c:gives_number",
            .reason = "casts"},
           {.code = R"(void memsets_all(struct fuse_io_args *ia) { memset(ia, 0, 1UL << 20); })",
            .where = "fs/fuse/file.c:memsets_all",
            .reason = "mem"},
           {.code = R"(void writes_number(struct fuse_io_args *ia) { *(int *)ia = 1; })",
            .where = "fs/fuse/file.c:writes_number",
            .reason = "disallowed pointer cast on tracked type"},
           {.code = R"(static struct fuse_args still_args;
void sets_fixed(void) { still_args.force = 1; })",
            .where = "fs/fuse/file.c:sets_fixed",
            .reason = "access to tracked global still_args"},
           {.code = R"(void asks_end(struct fuse_io_args *ia) {
  void (*fn)(struct fuse_args *, int) = ia->args.end;
  if (fn) ask();
})",
            .where = "fs/fuse/file.c:asks_end",
            .reason = "disallowed use of fuse_args.end"},
           {.code = R"(void unused_args(struct fuse_chan *fch) {
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (IS_ERR(req)) return;
  req->args = (void *)0;
  kmem_cache_free(fch->cache, req);
})"},
           {.code = R"(void drops_unused(struct fuse_chan *fch) {
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (IS_ERR(req)) return;
  req->args = (void *)0;
})"},
           {.code = R"(void new_beside_last(struct fuse_file *ff, struct fuse_io_args *of_others) {
  struct fuse_io_args *ia = fuse_io_alloc();
  of_others->n = 1;
  if (refcount_dec_and_test(&ff->count)) kfree(ff);
  of_others->n = 2;
  kfree(ia);
})"},
           {.code = R"(void counts_by_pointer(struct fuse_file *ff) {
  refcount_t *count = &ff->count;
  if (refcount_dec_and_test(count)) ask();
})"},
           {.code = R"(void faults(void) {
  struct fuse_io_args *ia = ERR_PTR(-5);
  if (ia->args.force) ask();
  ia->args.force = 1;
})"},
           {.code = R"(void finishes_sent(struct fuse_chan *fch) {
  struct fuse_req *req = fuse_get_req(fch, 0);
  struct fuse_args args = {};
  if (IS_ERR(req)) return;
  fuse_args_to_req(req, &args);
  refcount_inc(&req->count);
  fuse_send_one(&fch->iq, req);
  fuse_request_end(req);
  if ((char)prepare_to_wait_event(&req->waitq)) ask();
  while (!test_bit(FR_FINISHED, &req->flags)) ask();
  fuse_put_request(req);
})"},
           {.code = R"(typedef struct { int of; } of_one;
void writes_through(struct folio *folio, of_one one) {
  *(_Bool *)folio = 1;
  *(char *)folio = 1;
  *(of_one *)folio = one;
  ++*(int *)folio;
})"},
           {.code = R"(static int exported_number = 1;
static void *__attribute__((section(".discard.addressable")))
    exported_data = (void *)&exported_number;
static void *__attribute__((section(".discard.addressable")))
    exported_sender = (void *)&fuse_simple_background;)"},
           {.code = R"(void twice_last(struct fuse_file *ff, struct fuse_file **all) {
  if (!refcount_dec_and_test(&ff->count)) return;
  struct fuse_file *other = all[1];
  other->args->release_args.args.end = fuse_release_end;
  kfree(ff);
})",
            .where = "fs/fuse/file.c:twice_last",
            .reason = "sets end"},
           {.code = R"(void attached_then_freed(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (IS_ERR(req) || !ia) return;
  fuse_args_to_req(req, &ia->args);
  kfree(ia);
})",
            .where = "fs/fuse/file.c:attached_then_freed",
            .reason = "frees arguments that a request points to"},
           {.code = R"(static void frees_deep(struct fuse_io_args *ia) { kfree(ia); }
static void frees_it(struct fuse_io_args *ia) { frees_deep(ia); }
void freed_by_another(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (IS_ERR(req) || !ia) return;
  fuse_args_to_req(req, &ia->args);
  refcount_inc(&req->count);
  fuse_send_one(&fch->iq, req);
  frees_it(ia);
})",
            .where = "fs/fuse/file.c:frees_deep",
            .reason = "frees arguments that a request points to"},
           {.code = R"(static struct fuse_args fixed_args;
void ends_fixed(struct fuse_io_args *ia) {
  if (ia->done) fixed_args.end(&fixed_args, 0);
})",
            .where = "fs/fuse/file.c:ends_fixed",
            .reason = "calls end without a known fuse_req"},
           {.code = R"(void counts_freed(struct fuse_file *ff) {
  kfree(ff);
  if (refcount_dec_and_test(&ff->count)) ask();
})",
            .where = "fs/fuse/file.c:counts_freed",
            .reason = "drops a reference after the last one"},
           {.code = R"(void finished_again(struct fuse_chan *fch, struct fuse_req *req) {
  if (test_and_clear_bit(FR_FINISHED, &req->flags)) ask();
})",
            .where = "fs/fuse/file.c:finished_again",
            .reason = "it clears FR_FINISHED"},
           {.code = R"(void lists_attached(struct fuse_chan *fch, struct list_head *h) {
  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (IS_ERR(req) || !wpa) return;
  fuse_args_to_req(req, &wpa->ia.args);
  list_add_tail(&wpa->list, h);
})",
            .where = "fs/fuse/file.c:lists_attached",
            .reason = "puts arguments in a list that may be sent already"},
           {.code = R"(void lists_others(struct fuse_writepage_args *wpa, struct list_head *h) {
  list_add_tail(&wpa->list, h);
  list_add_tail(&wpa->list, h);
})",
            .where = "fs/fuse/file.c:lists_others",
            .reason = "puts arguments in a list that may be sent already"},
           {.code = R"(void error_of_any(struct fuse_io_args *ia) { look((void *)PTR_ERR(ia)); })",
            .where = "fs/fuse/file.c:error_of_any",
            .reason = "PTR_ERR"},
           {.code = R"(void memsets_bytes(struct fuse_io_args *ia) {
  void *at = ia;
  memset(at, 0, 8);
})",
            .where = "fs/fuse/file.c:memsets_bytes",
            .reason = "mem"},
           {.code = R"(void copies_struct(struct fuse_io_args *ia) { ++*(int *)ia; })",
            .where = "fs/fuse/file.c:copies_struct",
            .reason = ""},
           {.code = "void sent_to_list(struct fuse_chan *fch, struct list_head *h) {\n"
                    "  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);\n"
                    "  if (!wpa) return;\n"
                    "  if (!fuse_simple_background(fch, &wpa->ia.args, 0))\n"
                    "    list_add_tail(&wpa->list, h);\n"
                    "}",
            .where = "fs/fuse/file.c:sent_to_list",
            .reason = "puts arguments in a list that may be sent already"},
           {.code = "void listed_then_sent(struct fuse_chan *fch, struct list_head *h) {\n"
                    "  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);\n"
                    "  if (!wpa) return;\n"
                    "  list_add_tail(&wpa->list, h);\n"
                    "  fuse_simple_background(fch, &wpa->ia.args, 0);\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "sends arguments that others may have"},
           // Who takes them out of the list may send them, and is followed from there.
           {.code = "void only_listed(struct fuse_chan *fch, struct list_head *h) {\n"
                    "  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);\n"
                    "  if (wpa) list_add_tail(&wpa->list, h);\n"
                    "}"},
           {.code = "void overwritten(struct fuse_chan *fch) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  struct fuse_args none = {};\n"
                    "  if (!ia) return;\n"
                    "  ia->args.end = fuse_read_end;\n"
                    "  if (!fuse_simple_background(fch, &ia->args, 0)) ia->args = none;\n"
                    "}",
            .where = "fs/fuse/file.c:overwritten",
            .reason = "modifies object after async send"},
           {.code = "void copied_end(struct fuse_chan *fch) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  struct fuse_args other = {};\n"
                    "  if (!ia) return;\n"
                    "  other.end = fuse_read_end;\n"
                    "  ia->args = other;\n"
                    "  fuse_simple_request(fch, &ia->args);\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.code = "void put_twice(struct fuse_file *ff) {\n"
                    "  if (refcount_dec_and_test(&ff->count) &&\n"
                    "      refcount_dec_and_test(&ff->count))\n"
                    "    kfree(ff);\n"
                    "}",
            .where = "fs/fuse/file.c:put_twice",
            .reason = "drops a reference after the last one"},
           {.code = "long error_of_any(struct fuse_chan *fch) {\n"
                    "  return PTR_ERR(fuse_get_req(fch, 0));\n"
                    "}",
            .where = "fs/fuse/file.c:error_of_any",
            .reason = "PTR_ERR may give a tracked object on"},
           {.code = "void exported_ends(struct fuse_req *req) {\n"
                    "  req->args->end(req->args, 0);\n"
                    "}\n"
                    "static void *__attribute__((used, section(\".discard.addressable\")))\n"
                    "    __UNIQUE_ID_a1 = (void *)&exported_ends;",
            .where = "fs/fuse/file.c:exported_ends",
            .reason = "calls end without atomic FR_FINISHED gate"},
           // The values of conditions, and of numbers that no path follows.
           {.code = "void values(struct fuse_chan *fch, int n) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  int both = ia && n, one = ia || n;\n"
                    "  int more = +n + ~n + __extension__ n;\n"
                    "  if (!ia) return;\n"
                    "  if (both && one && more) {}\n"
                    "  n++; --n; n--;\n"
                    "  switch (n) {\n"
                    "    case 1: ia->args.end = fuse_read_end;\n"
                    "      if (fuse_simple_background(fch, &ia->args, 0)) kfree(ia);\n"
                    "      break;\n"
                    "    default: fuse_simple_request(fch, &ia->args); kfree(ia);\n"
                    "  }\n"
                    "}"},
           // A `&&` that was true.
           {.code = "void both_then_sent(struct fuse_chan *fch, int n) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  _Bool some = ia && n;\n"
                    "  if (!some) return;\n"
                    "  fuse_simple_request(fch, &ia->args);\n"
                    "}"},
           {.code = "void moved(struct fuse_chan *fch) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  ia++;\n"
                    "  fuse_simple_request(fch, &ia->args);\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.code = "void in_switch(struct fuse_chan *fch, int n) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  ia->args.end = fuse_read_end;\n"
                    "  switch (n) {\n"
                    "    case 1: fuse_simple_background(fch, &ia->args, 0);\n"
                    "    default: fuse_simple_background(fch, &ia->args, 0);\n"
                    "  }\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.code = "struct fuse_args of_all;\n"
                    "void of_global(struct fuse_chan *fch) {\n"
                    "  of_all.end = fuse_read_end;\n"
                    "  fuse_simple_background(fch, &of_all, 0);\n"
                    "}",
            .where = "fs/fuse/file.c:of_global",
            .reason = "sets end of unknown arguments"},
           {.code = "void of_static(struct fuse_chan *fch) {\n"
                    "  static struct fuse_args kept;\n"
                    "  fuse_simple_request(fch, &kept);\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "attaches args to non-fresh req or wrong args"},
           {.code = "int req_two_args(struct fuse_chan *fch, struct fuse_args *a,\n"
                    "                 struct fuse_args *b) {\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return 0;\n"
                    "  req->args = a; req->args = b;\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  return 0;\n"
                    "}",
            .where = "fs/fuse/file.c:req_two_args",
            .reason = "may send more than once"},
           {.code = "void list_two(struct fuse_chan *fch, struct list_head *h) {\n"
                    "  struct fuse_writepage_args *a =\n"
                    "      list_first_entry_or_null(h, struct fuse_writepage_args, list);\n"
                    "  struct fuse_writepage_args *b =\n"
                    "      list_first_entry_or_null(h, struct fuse_writepage_args, list);\n"
                    "  if (!a || !b) return;\n"
                    "  list_del_init(&a->list);\n"
                    "  fuse_simple_background(fch, &a->ia.args, 0);\n"
                    "  fuse_simple_background(fch, &b->ia.args, 0);\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           // They are still in the list that they were found in: another link
           // was taken out, or which one is not told.
           {.code = TakesByLink("list_del_init(&a->b.list);"),
            .where = "fs/fuse/file.c:takes",
            .reason = "sets end of arguments that others may have"},
           {.code = TakesByLink("struct list_head *at = &a->a.list;\n"
                                "  list_del_init(at);"),
            .where = "fs/fuse/file.c:takes",
            .reason = "sets end of arguments that others may have"},
           // Another link of what was found does not lead to another list.
           {.code = TakesByLink("a = container_of(&a->b.list, struct linked, "
                                "b.list);\n"
                                "  list_del_init(&a->b.list);"),
            .where = "fs/fuse/file.c:takes",
            .reason = "sets end of arguments that others may have"},
           // Who reads the list may still find them.
           {.code = TakesByLink("list_del_rcu(&a->a.list);"),
            .where = "fs/fuse/file.c:takes",
            .reason = "sets end of arguments that others may have"},
           {.code = TakesByLink("list_del(&a->a.list);")},
           // Out of the list, they are of this path alone.
           {.code = "void del_twice(struct fuse_chan *fch, struct list_head *h) {\n"
                    "  struct fuse_writepage_args *a =\n"
                    "      list_first_entry_or_null(h, struct fuse_writepage_args, list);\n"
                    "  if (!a) return;\n"
                    "  list_del_init(&a->list);\n"
                    "  list_del_init(&a->list);\n"
                    "  fuse_simple_background(fch, &a->ia.args, 0);\n"
                    "}"},
           // Of a part, no more than its size.
           {.code = "unsigned long copy_from_user(void *to, const void "
                    "*from, unsigned long n);\n"
                    "void copies_a_part(struct fuse_req *req, const void "
                    "*u) {\n"
                    "  copy_from_user(&req->out.error, u, "
                    "sizeof(req->out.error));\n"
                    "}"},
           {.code = "unsigned long copy_from_user(void *to, const void "
                    "*from, unsigned long n);\n"
                    "void copies_past(struct fuse_req *req, const void *u) "
                    "{\n"
                    "  copy_from_user(&req->out.error, u, sizeof(*req));\n"
                    "}",
            .where = "fs/fuse/file.c:copies_past",
            .reason = "gives an object, or an address in one, to copy_from_user"},
           {.code = "unsigned long copy_from_user(void *to, const void "
                    "*from, unsigned long n);\n"
                    "void copies_any(struct fuse_req *req, const void *u, "
                    "unsigned long n) {\n"
                    "  copy_from_user(&req->out.error, u, n);\n"
                    "}",
            .where = "fs/fuse/file.c:copies_any",
            .reason = "gives an object, or an address in one, to copy_from_user"},
           {.code = "unsigned long copy_from_user(void *to, const void "
                    "*from, unsigned long n);\n"
                    "static void own_copy(void *to, const void *u, "
                    "unsigned long n) {\n"
                    "  if (copy_from_user((to), u, n)) return;\n"
                    "}\n"
                    "void by_own(struct fuse_req *req, const void *u) {\n"
                    "  own_copy(&req->out.error, u, "
                    "sizeof(req->out.error));\n"
                    "}"},
           {.code = "unsigned long copy_from_user(void *to, const void "
                    "*from, unsigned long n);\n"
                    "static void own_copy(void *to, const void *u, "
                    "unsigned long n) {\n"
                    "  if (copy_from_user((to), u, n)) return;\n"
                    "}\n"
                    "void by_own_past(struct fuse_req *req, const void *u) "
                    "{\n"
                    "  own_copy(&req->out.error, u, sizeof(*req));\n"
                    "}",
            .where = "fs/fuse/file.c:own_copy",
            .reason = "gives an object, or an address in one, to copy_from_user"},
           {.code = "unsigned long copy_from_user(void *to, const void "
                    "*from, unsigned long n);\n"
                    "static void own_copy(void *to, const void *u, "
                    "unsigned long n) {\n"
                    "  n += 8;\n"
                    "  if (copy_from_user((to), u, n)) return;\n"
                    "}\n"
                    "void by_own_changed(struct fuse_req *req, const void "
                    "*u) {\n"
                    "  own_copy(&req->out.error, u, "
                    "sizeof(req->out.error));\n"
                    "}",
            .where = "fs/fuse/file.c:own_copy",
            .reason = "gives an object, or an address in one, to copy_from_user"},
           {.code = "unsigned long copy_from_user(void *to, const void "
                    "*from, unsigned long n);\n"
                    "static void own_copy(void *to, const void *u, "
                    "unsigned long n) {\n"
                    "  if (copy_from_user((to), u, 64)) return;\n"
                    "}\n"
                    "void by_own_other(struct fuse_req *req, const void "
                    "*u) {\n"
                    "  own_copy(&req->out.error, u, "
                    "sizeof(req->out.error));\n"
                    "}",
            .where = "fs/fuse/file.c:own_copy",
            .reason = "gives an object, or an address in one, to copy_from_user"},
           {.code = "void sets_a_part(struct fuse_req *req) {\n"
                    "  memset(&req->out.error, 0, sizeof(req->out.error));\n"
                    "}"},
           {.code = "void sets_past(struct fuse_req *req) {\n"
                    "  memset(&req->out.error, 0, sizeof(*req));\n"
                    "}",
            .where = "fs/fuse/file.c:sets_past",
            .reason = "disallowed memset on tracked object"},
           {.code = "void sets_any(struct fuse_req *req, unsigned long n) {\n"
                    "  memset(&req->out.error, 0, n);\n"
                    "}",
            .where = "fs/fuse/file.c:sets_any",
            .reason = "disallowed memset on tracked object"},
           // An error is not null.
           {.code = "void error_is_true(struct fuse_chan *fch) {\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (!IS_ERR(req)) { fuse_put_request(req); return; }\n"
                    "  if (!req) fuse_request_end(req);\n"
                    "}"},
           {.code = "void casts_of_truth(struct fuse_chan *fch, long n) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  if ((_Bool)n) {}\n"
                    "  if ((_Bool)ia) {}\n"
                    "  if ((void *)ia) {}\n"
                    "  if ((int)n) {}\n"
                    "  if ((long)(int)n) {}\n"
                    "  fuse_simple_request(fch, &ia->args);\n"
                    "}",
            .where = "fs/fuse/file.c:casts_of_truth",
            .reason = "disallowed cast of tracked type to void *"},
           // Whether there is an `end` says nothing of it.
           {.code = "void asks_end(struct fuse_args *args) {\n"
                    "  if (args->end) {}\n"
                    "}"},
           // Numbers that others may change.
           {.code = "void asks_others(struct fuse_chan *fch) {\n"
                    "  static int count;\n"
                    "  int n;\n"
                    "  look(&n);\n"
                    "  if (count) {}\n"
                    "  if (n) {}\n"
                    "  if (n) fuse_hdr_request(fch, (void *)0);\n"
                    "}"},
           {.code = "void local_type(struct fuse_chan *fch) {\n"
                    "  struct own { int a; };\n"
                    "  extern int there;\n"
                    "  struct fuse_args a = {};\n"
                    "  if (there) fuse_simple_request(fch, &a);\n"
                    "}"},
           // The path ends at the null.
           {.code = "void steps_null(struct fuse_chan *fch) {\n"
                    "  struct fuse_io_args *none = (void *)0;\n"
                    "  none->n++;\n"
                    "  fuse_simple_request(fch, &none->args);\n"
                    "}"},
           // What a table gives on may be called with anything.
           {.code = "void part_of_table(struct fuse_chan *fch) {\n"
                    "  look(&fuse_iomap_read_ops.flags);\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.code = "void asks_table(struct iomap_read_folio_ctx *ctx) {\n"
                    "  if (fuse_iomap_read_ops.flags) {}\n"
                    "  if (fuse_iomap_direct_ops.read_folio_range) {}\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.code = "static const struct iomap_read_ops by_address_ops = {\n"
                    "  .submit_read = &fuse_iomap_read_submit,\n"
                    "};\n"
                    "void by_address(struct iomap_read_folio_ctx *ctx) {\n"
                    "  by_address_ops.submit_read(ctx);\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.code = "void whole_store(struct fuse_chan *fch, struct "
                    "fuse_io_args *from) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  *ia = *from;\n"
                    "  fuse_simple_request(fch, &ia->args);\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.code = "struct fuse_req *error_of_number(int n) {\n"
                    "  if (!n) return ERR_PTR(0);\n"
                    "  return ERR_PTR(n);\n"
                    "}"},
           {.code = "void many_states(struct fuse_chan *fch) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  int v0 = ask();\n"
                    "  int v1 = ask();\n"
                    "  int v2 = ask();\n"
                    "  int v3 = ask();\n"
                    "  int v4 = ask();\n"
                    "  int v5 = ask();\n"
                    "  int v6 = ask();\n"
                    "  int v7 = ask();\n"
                    "  int v8 = ask();\n"
                    "  int v9 = ask();\n"
                    "  int v10 = ask();\n"
                    "  int v11 = ask();\n"
                    "  int v12 = ask();\n"
                    "  int v13 = ask();\n"
                    "  int v14 = ask();\n"
                    "  if (v0) {}\n"
                    "  if (v1) {}\n"
                    "  if (v2) {}\n"
                    "  if (v3) {}\n"
                    "  if (v4) {}\n"
                    "  if (v5) {}\n"
                    "  if (v6) {}\n"
                    "  if (v7) {}\n"
                    "  if (v8) {}\n"
                    "  if (v9) {}\n"
                    "  if (v10) {}\n"
                    "  if (v11) {}\n"
                    "  if (v12) {}\n"
                    "  if (v13) {}\n"
                    "  if (v14) {}\n"
                    "  if (v0 + v1 + v2 + v3 + v4 + v5 + v6 + v7 + v8 + v9 "
                    "+ v10 + v11 + v12 + v13 + v14) {}\n"
                    "  fuse_simple_request(fch, &ia->args);\n"
                    "}",
            .where = "fs/fuse/file.c:many_states",
            .reason = "it has too many states to follow"},
           // One that only its unit can name is a sender too.
           {.code = "static int static_send(struct fuse_chan *fch, struct "
                    "fuse_args *args) {\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return -12;\n"
                    "  fuse_args_to_req(req, args);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  return 0;\n"
                    "}\n"
                    "int calls_static(struct fuse_chan *fch, struct "
                    "fuse_args *args) {\n"
                    "  return static_send(fch, args);\n"
                    "}"},
           // Bits of another word.
           {.code = "void bits_elsewhere(struct fuse_req *req) {\n"
                    "  unsigned long word = 0;\n"
                    "  set_bit(1, &word);\n"
                    "  __set_bit(FR_BACKGROUND, &word);\n"
                    "}"},
           {.code = "unsigned long flags_by_hand(struct fuse_req *req) {\n"
                    "  return ({ req->flags; }) + 1;\n"
                    "}",
            .where = "fs/fuse/file.c:flags_by_hand",
            .reason = "direct access to fuse_req.flags"},
           // A branch that is never taken.
           {.code = "void never_run(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  if (0) fuse_simple_request(fch, &a);\n"
                    "  while (1) {\n"
                    "    if (ask()) break;\n"
                    "  }\n"
                    "}"},
           {.code = "void goto_asm(struct fuse_chan *fch, struct "
                    "fuse_io_args *ia) {\n"
                    "  int n;\n"
                    "  asm(\"\" : \"=r\"(n) : \"r\"(ia));\n"
                    "  if (n) fuse_simple_request(fch, &ia->args);\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.code = "void end_of_void(struct fuse_chan *fch, void *p) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  ia->args.end = p;\n"
                    "  fuse_simple_background(fch, &ia->args, 0);\n"
                    "}",
            .where = "fs/fuse/file.c:end_of_void",
            .reason = "sets end to what is no function"},
           // A request points to arguments of a stack that is gone.
           {.code = "void attach_local(struct fuse_req *req) {\n"
                    "  struct fuse_args a = {}; req->args = &a;\n"
                    "}",
            .where = "fs/fuse/file.c:attach_local",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void send_local(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "}",
            .where = "fs/fuse/file.c:send_local",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void notify_local(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  fuse_simple_notify_reply(fch, &a);\n"
                    "}",
            .where = "fs/fuse/file.c:notify_local",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void attach_lost(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "}",
            .where = "fs/fuse/file.c:attach_lost",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void asks_another(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  while (!test_bit(FR_WAITING, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:asks_another",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void asks_once(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (test_bit(FR_FINISHED, &req->flags)) {}\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:asks_once",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void asks_before(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  __set_bit(FR_FINISHED, &req->flags);\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:asks_before",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void two_requests(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  fuse_simple_notify_reply(fch, &a);\n"
                    "  fuse_simple_request(fch, &a);\n"
                    "}",
            .where = "fs/fuse/file.c:two_requests",
            .reason = "loses arguments of its stack that a request points to"},
           // Once it is finished, nobody reads them.
           {.code = "void wait_local(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}"},
           // Forms of C that only these have.
           {.code = "void odd_forms(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  int of_here(void);\n"
                    "  for (;;) {\n"
                    "    if (ask()) break;\n"
                    "  }\n"
                    "  fuse_simple_request(fch, &a);\n"
                    "}"},
           {.code = "void given_request(struct fuse_iqueue *fiq, struct fuse_req *req) {\n"
                    "  struct fuse_args a = {};\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  fuse_send_one(fiq, req);\n"
                    "}",
            .where = "fs/fuse/file.c:given_request",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void sent_twice(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_args b = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  fuse_args_to_req(req, &b);\n"
                    "  while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:sent_twice",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "struct opaque_ext *ext_op(void);\n"
                    "void asks_unknown(struct fuse_chan *fch) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  ia->op = ext_op();\n"
                    "  if (ia->op) fuse_simple_request(fch, &ia->args);\n"
                    "  kfree(ia);\n"
                    "}"},
           {.code = "void free_around(struct fuse_chan *fch) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  struct fuse_args *args = &ia->args;\n"
                    "  args->end = fuse_read_end;\n"
                    "  if (fuse_simple_background(fch, args, 0)) return;\n"
                    "  kfree((struct fuse_io_args *)((void *)args -\n"
                    "      __builtin_offsetof(struct fuse_io_args, args)));\n"
                    "}",
            .where = "fs/fuse/file.c:free_around",
            .reason = "frees object after async send"},
           {.code = "static void table_sub(struct iomap_read_folio_ctx *ctx) {\n"
                    "  struct fuse_fill_read_data *data = ctx->read_ctx;\n"
                    "  if (!data->ia) return;\n"
                    "  data->ia->args.end = fuse_read_end;\n"
                    "  fuse_simple_background(data->fch, &data->ia->args, 0);\n"
                    "  fuse_simple_background(data->fch, &data->ia->args, 0);\n"
                    "}\n"
                    "static const struct { int n; struct iomap_read_ops ops; } two_ops = {\n"
                    "  1, { .read_folio_range = table_sub } };\n"
                    "void by_part_of_table(struct fuse_chan *fch) {\n"
                    "  struct fuse_fill_read_data data = { .fch = fch };\n"
                    "  struct iomap_read_folio_ctx ctx = { .read_ctx = &data };\n"
                    "  iomap_readahead_ops(&two_ops.ops, &ctx);\n"
                    "}",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "may send more than once"},
           {.code = "static void table_send(struct fuse_chan *fch, struct fuse_args *args) {\n"
                    "  args->end = fuse_read_end;\n"
                    "  fuse_simple_background(fch, args, 0);\n"
                    "}\n"
                    "static const struct { void (*send)(struct fuse_chan *, struct fuse_args *); }\n"
                    "    send_ops = { .send = &table_send };\n"
                    "void by_table(struct fuse_chan *fch) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  send_ops.send(fch, &ia->args);\n"
                    "  kfree(ia);\n"
                    "}",
            .where = "fs/fuse/file.c:by_table",
            .reason = "frees object after async send"},
           {.code = "static int some_int;\n"
                    "static const struct { struct { int *in; }; int *at; } int_ops = {\n"
                    "  { &some_int }, &some_int };\n"
                    "void asks_table(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  if (int_ops.in && int_ops.at) fuse_simple_request(fch, &a);\n"
                    "}"},
           {.code = "void sets_list(struct fuse_chan *fch, struct list_head h) {\n"
                    "  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);\n"
                    "  if (!wpa) return;\n"
                    "  wpa->ia.tail = (void *)0;\n"
                    "  wpa->list = h;\n"
                    "  if (!fuse_simple_background(fch, &wpa->ia.args, 0)) wpa->list = h;\n"
                    "}",
            .where = "fs/fuse/file.c:sets_list",
            .reason = "modifies object after async send"},
           // What a wait may return is in its body: an error is one as an int too.
           {.code = "void killed_local(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  int err = wait_event_killable(prepare_to_wait_event, req->waitq,\n"
                    "                                test_bit(FR_FINISHED, &req->flags));\n"
                    "  if (err)\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}"},
           {.code = "void killed_wide(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  int err = wait_event_killable(wait_wide, req->waitq,\n"
                    "                                test_bit(FR_FINISHED, &req->flags));\n"
                    "  if (err)\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:killed_wide",
            .reason = "loses arguments of its stack that a request points to"},
           // Nobody sets a flag of arguments that this path zeroed.
           {.code = "void abort_local(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (!req->args->abort_on_kill)\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}"},
           {.code = "void abort_named(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = { .abort_on_kill = 1 };\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (!req->args->abort_on_kill)\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:abort_named",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void abort_maybe(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  a.abort_on_kill = ask();\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (!req->args->abort_on_kill)\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:abort_maybe",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void abort_unknown(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a;\n"
                    "  a.end = (void *)0;\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (!req->args->abort_on_kill)\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:abort_unknown",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void abort_copied(struct fuse_chan *fch) {\n"
                    "  struct fuse_args b = { .abort_on_kill = 1 };\n"
                    "  struct fuse_args a = {};\n"
                    "  a = b;\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (!req->args->abort_on_kill)\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:abort_copied",
            .reason = "loses arguments of its stack that a request points to"},
           {.code = "void sets_shared(struct fuse_req *req) { req->args->abort_on_kill = 1; }\n"
                    "void abort_shared(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (!req->args->abort_on_kill)\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:abort_shared",
            .reason = "loses arguments of its stack that a request points to"},
           // Those of a file are kept with no flag set.
           {.code = kPutsSync},
           {.code = kConditions},
           {.code = kCalls},
           {.code = kWrites},
           // What is written there is no flag.
           {.code = PutsSyncAndFills()},
           // The text of an assertion, as in container_of, has no type.
           {.code = "void asserts_first(struct fuse_chan *fch) {\n"
                    "  _Static_assert(sizeof(fch) > 1, \"a pointer\");\n"
                    "}"},
           // The one that takes it off its list has it alone.
           {.code = "bool fuse_remove_pending_req(struct fuse_req *req) {\n"
                    "  if (!test_bit(FR_PENDING, &req->flags)) return 0;\n"
                    "  list_del_init(&req->list);\n"
                    "  return 1;\n"
                    "}\n"
                    "void takes_back(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (!fuse_remove_pending_req(req))\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}"},
           {.code = "bool fuse_remove_pending_req(struct fuse_req *req) {\n"
                    "  if (!test_bit(FR_PENDING, &req->flags)) return 0;\n"
                    "  list_del_init(&req->list);\n"
                    "  return 1;\n"
                    "}\n"
                    "void takes_none(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  fuse_remove_pending_req(req);\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:takes_none",
            .reason = "loses arguments of its stack that a request points to"},
           // One that is declared otherwise is not known to.
           {.code = "bool fuse_remove_pending_req(struct fuse_req *req, int n) {\n"
                    "  if (!test_bit(FR_PENDING, &req->flags)) return 0;\n"
                    "  list_del_init(&req->list);\n"
                    "  return n;\n"
                    "}\n"
                    "void takes_by_other(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (!fuse_remove_pending_req(req, 1))\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}",
            .where = "fs/fuse/file.c:takes_by_other",
            .reason = "loses arguments of its stack that a request points to"},
           // The heap is as the stack: that is the bug of Linux 7.1.3.
           {.code = "void abort_heap(struct fuse_chan *fch) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  ia->args.abort_on_kill = 1;\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &ia->args);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (!req->args->abort_on_kill)\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "  kfree(ia);\n"
                    "}",
            .where = "fs/fuse/file.c:abort_heap",
            .reason = "frees arguments that a request points to"},
           {.code = "void wait_heap(struct fuse_chan *fch) {\n"
                    "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                    "  if (!ia) return;\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &ia->args);\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  if (!req->args->abort_on_kill)\n"
                    "    while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "  kfree(ia);\n"
                    "}"},
           // A BUG_ON does not return with them.
           {.code = "void stop_local(struct fuse_chan *fch) {\n"
                    "  struct fuse_args a = {};\n"
                    "  struct fuse_req *req = fuse_get_req(fch, 0);\n"
                    "  if (IS_ERR(req)) return;\n"
                    "  fuse_args_to_req(req, &a);\n"
                    "  if (test_bit(FR_BACKGROUND, &req->flags))\n"
                    "    __builtin_unreachable();\n"
                    "  refcount_inc(&req->count);\n"
                    "  fuse_send_one(&fch->iq, req);\n"
                    "  while (!test_bit(FR_FINISHED, &req->flags)) ask();\n"
                    "  fuse_put_request(req);\n"
                    "}"},
       }));

// Wrong fixtures where `end` may run after a failed send: every one must be
// refused at the right place and for the right reason.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    EndMayRunAfterFailedSend, WrongCaseTest,
    ::testing::ValuesIn(std::vector<WrongCase>{
           {.was = "  if (fch->connected) {\n"
                   "    list_add_tail(&req->list, &fch->bg_queue);\n"
                   "    queued = 1;\n"
                   "  }",
            .is = "  list_move_tail(&req->list, &fch->bg_queue);\n"
                  "  if (fch->connected) queued = 1;",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_background"},
           {.was = "  if (!fuse_request_queue_background(req)) {\n"
                   "    fuse_put_request(req);\n"
                   "    return -107;\n"
                   "  }",
            .is = "  int flag = 0; int *fp = &flag;\n"
                  "  fuse_request_queue_background(req);\n"
                  "  if (*fp) { fuse_put_request(req); return -107; }",
            .where = "fs/fuse/file.c:fuse_file_put",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_background"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_resend_maybe_async(struct fuse_chan *fch) {\n"
                  "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                  "  if (!ia) return;\n"
                  "  fuse_send_readpages(ia, fch, ask());\n"
                  "  __fuse_simple_request(fch, &ia->args);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_resend_maybe_async",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:__fuse_simple_request"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_double_arm_wrap(struct fuse_chan *fch) {\n"
                  "  struct fuse_io_args ia = {};\n"
                  "  ia.args.end = fuse_read_end;\n"
                  "  struct { struct fuse_args *p; } b = { .p = &ia.args };\n"
                  "  b.p->end = fuse_read_end;\n"
                  "  fuse_simple_request(fch, &ia.args);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_double_arm_wrap",
            .reason = "may pass armed or unknown end to"},
           // Background send calls fuse_request_end before returning -ENOTCONN.
           {.was = "  if (!fuse_request_queue_background(req)) {\n"
                   "    fuse_put_request(req);\n"
                   "    return -107;\n"
                   "  }",
            .is = "  if (!fuse_request_queue_background(req)) {\n"
                  "    fuse_request_end(req);\n"
                  "    return -107;\n"
                  "  }",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_background"},
           // Queues req into bg_queue before checking connected, returns 0.
           {.was = "  if (fch->connected) {\n"
                   "    list_add_tail(&req->list, &fch->bg_queue);\n"
                   "    queued = 1;\n"
                   "  }",
            .is = "  list_add_tail(&req->list, &fch->bg_queue);\n"
                  "  if (fch->connected) queued = 1;",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_background"},
           // io_uring queues req before checking queue->stopped, returns 0.
           {.was = "  if (queue->stopped) return 0;\n"
                   "  set_bit(FR_URING, &req->flags);\n"
                   "  req->ring_queue = queue;\n"
                   "  list_add_tail(&req->list, &queue->fuse_req_bg_queue);",
            .is = "  list_add_tail(&req->list, &queue->fuse_req_bg_queue);\n"
                  "  if (queue->stopped) return 0;\n"
                  "  set_bit(FR_URING, &req->flags);\n"
                  "  req->ring_queue = queue;",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_background"},
           // Notify reply sends req and then returns an error.
           {.was = "  fuse_send_one(&fch->iq, req);\n"
                   "  return 0;",
            .is = "  fuse_send_one(&fch->iq, req);\n"
                  "  return ask() ? -5 : 0;",
            .where = "fs/fuse/file.c:fuse_retrieve",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_notify_reply"},
           // Caller sets args->end and calls synchronous fuse_simple_request.
           {.was = "  if (async) {\n"
                   "    ia->args.end = fuse_read_end;\n"
                   "    err = fuse_simple_background(fch, &ia->args, 0);\n"
                   "    if (!err) return;\n"
                   "  } else {\n"
                   "    err = (int)fuse_simple_request(fch, &ia->args);\n"
                   "  }",
            .is = "  ia->args.end = fuse_read_end;\n"
                  "  err = (int)fuse_simple_request(fch, &ia->args);",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_request"},
           // Writepage args (with end set) sent via fuse_simple_request.
           {.was = "int err = fuse_simple_background(fch, &wpa->ia.args, 0);",
            .is = "int err = (int)fuse_simple_request(fch, &wpa->ia.args);",
            .where = "fs/fuse/file.c:fuse_writepage_locked",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_request"},
           // Designated initialiser sets end before fuse_simple_request.
           {.was = "  if (async) {\n"
                   "    ia->args.end = fuse_read_end;\n"
                   "    err = fuse_simple_background(fch, &ia->args, 0);\n"
                   "    if (!err) return;\n"
                   "  } else {\n"
                   "    err = (int)fuse_simple_request(fch, &ia->args);\n"
                   "  }",
            .is = "  struct fuse_args a = { .end = fuse_read_end };\n"
                  "  err = (int)fuse_simple_request(fch, &a);",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "fuse_args initialised with non-null end"},
           // Unfollowed call on a local with end set before
           // fuse_simple_request.
           {.was = "    ia->args.end = fuse_read_end;\n"
                   "    err = fuse_simple_background(fch, &ia->args, 0);",
            .is = "    struct fuse_args a = {};\n"
                  "    a.end = fuse_read_end;\n"
                  "    look(&a);\n"
                  "    err = (int)fuse_simple_request(fch, &a);",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "gives an object, or an address in one, to look"},
           // Unfollowed call on a zeroed local leaves end unknown before
           // fuse_simple_request.
           {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
            .is = "    struct fuse_args a = {};\n"
                  "    look(&a);\n"
                  "    err = (int)fuse_simple_request(fch, &a);",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "gives an object, or an address in one, to look"},
           // Setting end at an unknown array index before fuse_simple_request.
           {.was = "    ia->args.end = fuse_read_end;\n"
                   "    err = fuse_simple_background(fch, &ia->args, 0);",
            .is = "    struct fuse_args a[2] = {}; int i = ask() & 1;\n"
                  "    a[i].end = fuse_read_end;\n"
                  "    err = (int)fuse_simple_request(fch, &a[i]);",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "sets end of unknown arguments"},
           // Setting end of what a ?: gives.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void arm_either(struct fuse_io_args *ia) {\n"
                  "  struct fuse_args *p = ask() ? &ia->args : (void *)0;\n"
                  "  if (p) p->end = fuse_read_end;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:arm_either",
            .reason = "sets end on object after async send"},
           // Setting end through a helper parameter and sending in the caller.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "static void arm(struct fuse_args *a) { a->end = "
                  "fuse_read_end; }\n"
                  "long send_armed(struct fuse_chan *fch) {\n"
                  "  struct fuse_args a = {}; arm(&a);\n"
                  "  return fuse_simple_request(fch, &a);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:send_armed",
            .reason = "may pass armed or unknown end to "
                      "fs/fuse/dev.c:fuse_simple_request"},
           // Another function sets end on ff->args without freeing ff,
           // tainting fuse_file.args for fuse_file_put's synchronous branch.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void poison_file(struct fuse_file *ff) {\n"
                  "  ff->args->release_args.args.end = fuse_read_end;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:poison_file",
            .reason = "sets end of arguments that others may have"},
           // Setting end on ff->args through a helper parameter taints
           // fuse_file.args for fuse_file_put's synchronous branch.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "static void arm_release(struct fuse_args *a) {\n"
                  "  a->end = fuse_read_end;\n"
                  "}\n"
                  "void poison_via_param(struct fuse_file *ff) {\n"
                  "  arm_release(&ff->args->release_args.args);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:arm_release",
            .reason = "sets end of arguments that others may have"},
           // Copying struct fuse_file whole aliases ff->args across two
           // owners.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void dup_file(struct fuse_file *dst, "
                  "struct fuse_file *src) {\n"
                  "  *dst = *src;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:dup_file",
            .reason = "record assignment on tracked type"},
           // Sharing ff->args between two fuse_file owners breaks uniqueness.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void share_file_args(struct fuse_file *dst, "
                  "struct fuse_file *src) {\n"
                  "  dst->args = src->args;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:share_file_args",
            .reason = "keeps arguments that others may have in fuse_file.args"},
           // Leaking ff->args to a global and setting end through that global.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "static struct fuse_args *g_leaked;\n"
                  "void leak_ff_args(struct fuse_file *ff) {\n"
                  "  g_leaked = &ff->args->release_args.args;\n"
                  "}\n"
                  "void arm_leaked(void) { g_leaked->end = fuse_read_end; }\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:g_leaked",
            .reason = "global variable of tracked type"},
           // Forgetting data->ia = NULL after fuse_send_readpages leaves an
           // armed ia in data.ia for the next iomap_readahead iteration.
           {.was = "    fuse_send_readpages(ia, data->fch, ask());\n"
                   "    data->ia = (void *)0;",
            .is = "    fuse_send_readpages(ia, data->fch, ask());",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "sets end on object after async send"},
           // Passing a local ops table whose callback reaches an unsafe send
           // to an unfollowed external function must be refused.
           {.was = "  iomap_readahead(&ctx);",
            .is = "  unfollowed_iomap(&ctx);",
            .where = "fs/fuse/file.c:fuse_readahead",
            .reason = "gives a struct with a slot to unfollowed_iomap"},
           // Storing one freshly allocated fuse_file_args into two fuse_files
           // breaks unique ownership.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void alias_alloc(struct fuse_file *a, struct fuse_file *b) "
                  "{\n"
                  "  union fuse_file_args *p = kzalloc_noprof(sizeof(*p), 0);\n"
                  "  a->args = p; b->args = p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:alias_alloc",
            .reason = "keeps arguments that others may have in fuse_file.args"},
           // Passing ff->args to an unfollowed external function leaks it.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void external_ff(struct fuse_file *ff) {\n"
                  "  look(&ff->args->release_args.args);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:external_ff",
            .reason = "gives an object, or an address in one, to look"},
           // Passing ff->args to inline assembly leaks it.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void asm_ff(struct fuse_file *ff) {\n"
                  "  __asm__ volatile(\"\" : : \"r\"(ff->args));\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:asm_ff",
            .reason = "inline assembly on tracked object"},
           // Returning a void * pointing to an armed fuse_args is refused.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void *make_void_armed(void) {\n"
                  "  struct fuse_io_args *p = kzalloc_noprof(sizeof(*p), 0);\n"
                  "  if (p) p->args.end = fuse_read_end;\n"
                  "  return p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:make_void_armed",
            .reason = "disallowed cast of tracked type to void *"},
           // Non-zero-offset or integer store into ff->args.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_ff_offset(struct fuse_file *ff) {\n"
                  "  union fuse_file_args *p = kzalloc_noprof(sizeof(*p), 0);\n"
                  "  if (p) ff->args = p + 1;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_ff_offset",
            .reason = "disallowed binary operator on tracked object"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_ff_int(struct fuse_file *ff) {\n"
                  "  ff->args = (union fuse_file_args *)1;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_ff_int",
            .reason = "disallowed cast kind on tracked type"},
           // Passing a sync helper callback loaded from a local ops table or
           // an end setter function pointer to an unfollowed function is
           // refused.
           {.was = "  if (ask()) {\n    iomap_readahead(&ctx);",
            .is = "  if (ask()) {\n"
                  "    void (*cb)(struct iomap_read_folio_ctx *) = "
                  "ctx.ops->read_folio_range;\n"
                  "    look(cb);\n"
                  "    iomap_readahead(&ctx);",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "sets end on object after async send"},
           // Taking the address of a local ops-table callback disqualifies it.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void take_cb(void) { look(&fuse_iomap_read_submit); }\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "sets end on object after async send"},
           // External function setting end on an unnamed struct parameter.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "typedef struct { struct fuse_args a; } ext_anon_t;\n"
                  "void ext_arm_anon(ext_anon_t *p) {\n"
                  "  p->a.end = fuse_read_end;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:ext_arm_anon",
            .reason = "sets end on object after async send"},
           // File-scope struct fuse_file initialiser taints fuse_file.args.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "static union fuse_file_args g_fa;\n"
                  "static struct fuse_file g_ff = { .args = &g_fa };\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:g_ff",
            .reason = "global variable of tracked type"},
           // Casting struct fuse_file * to char * aliases ff->args.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void cast_ff(struct fuse_file *ff) {\n"
                  "  char *p = (char *)ff; look(p);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:cast_ff",
            .reason = "disallowed pointer cast on tracked type"},
           // Placing struct fuse_file in a union aliases ff->args.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void union_ff(void) {\n"
                  "  union { struct fuse_file f; char raw[64]; } u = "
                  "{ .raw = {0} };\n"
                  "  look(&u);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse",
            .reason = "union  has a member that overlaps fuse_args.end"},
           // Non-const or externally visible ops table is refused.
           {.was = "static const struct iomap_read_ops fuse_iomap_read_ops = {",
            .is = "static struct iomap_read_ops fuse_iomap_read_ops = {",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "sets end on object after async send"},
           {.was = "static const struct iomap_read_ops fuse_iomap_read_ops = {",
            .is = "const struct iomap_read_ops fuse_iomap_read_ops = {",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "sets end on object after async send"},
           // Setting end through an external getter's fuse_args pointer.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "struct fuse_args *ext_get_args(void);\n"
                  "void arm_ext_ptr(void) {\n"
                  "  ext_get_args()->end = fuse_read_end;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:arm_ext_ptr",
            .reason = "gives an object, or an address in one, to ext_get_args"},
           // Storing a local ctx holding a callback table into shared memory.
           {.was = "  iomap_readahead(&ctx);",
            .is = "  static void *g_ctx; g_ctx = &ctx;\n"
                  "  iomap_readahead(&ctx);",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "sets end on object after async send"},
           // Calling an unknown function pointer with a callback-bearing ctx.
           {.was = "  iomap_readahead(&ctx);",
            .is = "  void (*fn)(struct iomap_read_folio_ctx *) = "
                  "(void (*)(struct iomap_read_folio_ctx *))fch->cache;\n"
                  "  fn(&ctx);\n"
                  "  iomap_readahead(&ctx);",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "sets end on object after async send"},
           // Publishing fuse_iomap_read_ops in a global or non-local field.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "static const void *g_ops = &fuse_iomap_read_ops;\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "sets end on object after async send"},
           {.was = "  iomap_readahead(&ctx);",
            .is = "  fch->cache = (void *)&fuse_iomap_read_ops;\n"
                  "  iomap_readahead(&ctx);",
            .where = "fs/fuse/file.c:fuse_send_readpages",
            .reason = "sets end on object after async send"},
       }));

// Unfollowed C constructs that could hide an `end` call or a flag change must
// be refused at the right place and for the right reason.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    UnfollowedUsesOfEndAndFlags, WrongCaseTest,
    ::testing::ValuesIn(std::vector<WrongCase>{
           // Loading args->end into a local function pointer variable.
           {.was = "req->args->end(req->args, req->out.error);",
            .is = "{ void (*fn)(struct fuse_args *, int) = req->args->end;"
                  " fn(req->args, req->out.error); }",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "disallowed use of fuse_args.end"},
           // Copying struct fuse_args with memcpy.
           {.was = "if (args->end) __set_bit(FR_ASYNC, &req->flags);",
            .is = "struct fuse_args copy; memcpy(&copy, args, sizeof(copy));"
                  " if (args->end) __set_bit(FR_ASYNC, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "byte copy memcpy on tracked object"},
           // Unfollowed direct write to req->flags.
           {.was = "clear_bit(FR_PENDING, &req->flags);",
            .is = "req->flags = 0;",
            .where = "fs/fuse/dev.c:fuse_dev_queue_req",
            .reason = "direct access to fuse_req.flags"},
           // Unfollowed change_bit on req->flags.
           {.was = "clear_bit(FR_PENDING, &req->flags);",
            .is = "change_bit(FR_FINISHED, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_dev_queue_req",
            .reason = "direct access to fuse_req.flags"},
           // Variable bit index on req->flags (both call and local var).
           {.was = "clear_bit(FR_PENDING, &req->flags);",
            .is = "int b = ask(); clear_bit(b, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_dev_queue_req",
            .reason = "direct access to fuse_req.flags"},
           {.was = "clear_bit(FR_PENDING, &req->flags);",
            .is = "clear_bit(ask(), &req->flags);",
            .where = "fs/fuse/dev.c:fuse_dev_queue_req",
            .reason = "direct access to fuse_req.flags"},
           // Void cast of ia + 0 or ia + dynamic offset is refused.
           {.was = "  if (&ia->n != (void *)0) {}",
            .is = "  ia->tail = (void *)(ia + 0);",
            .where = "fs/fuse/file.c:fuse_retrieve",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "  if (&ia->n != (void *)0) {}",
            .is = "  ia->tail = (void *)(ia + ask());",
            .where = "fs/fuse/file.c:fuse_retrieve",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "  if (&ia->n != (void *)0) {}",
            .is = "  ia->tail = (void *)(1 + ia);",
            .where = "fs/fuse/file.c:fuse_retrieve",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "  if (&ia->n != (void *)0) {}",
            .is = "  ia->tail = (void *)(ia - 1);",
            .where = "fs/fuse/file.c:fuse_retrieve",
            .reason = "disallowed cast of tracked type to void *"},
           // Non-container_of statement expressions casting fuse_args to void *.
           {.was = "  if (&ia->n != (void *)0) {}",
            .is = "  struct fuse_io_args *x = ({ (struct fuse_io_args *)"
                  "((void *)ia + 0); });\n"
                  "  ia->tail = (void *)(x + 1);",
            .where = "fs/fuse/file.c:fuse_retrieve",
            .reason = "unverified void * cast to tracked type"},
           {.was = "  if (&ia->n != (void *)0) {}",
            .is = "  struct fuse_io_args *x = ({ (struct fuse_io_args *)"
                  "((void *)ia - ask()); });\n"
                  "  ia->tail = (void *)(x + 1);",
            .where = "fs/fuse/file.c:fuse_retrieve",
            .reason = "unverified void * cast to tracked type"},
           {.was = "  if (&ia->n != (void *)0) {}",
            .is = "  struct fuse_io_args *x = ({ void *p; p = (void *)ia;\n"
                  "    (struct fuse_io_args *)(p - 0); });\n"
                  "  ia->tail = (void *)(x + 1);",
            .where = "fs/fuse/file.c:fuse_retrieve",
            .reason = "disallowed cast of tracked type to void *"},
           // Copying struct fuse_args by assignment (rvalue and lvalue).
           {.was = "if (args->end) __set_bit(FR_ASYNC, &req->flags);",
            .is = "struct fuse_args make_a(void); struct fuse_args copy;"
                  " copy = make_a();"
                  " if (args->end) __set_bit(FR_ASYNC, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "record assignment on tracked type"},
           {.was = "if (args->end) __set_bit(FR_ASYNC, &req->flags);",
            .is = "struct fuse_args copy = *args; (void)copy;"
                  " if (args->end) __set_bit(FR_ASYNC, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "whole-record copy of tracked type"},
           // No call to args->end anywhere in fs/fuse.
           {.was = "  if (test_bit(FR_ASYNC, &req->flags))\n"
                   "    req->args->end(req->args, req->out.error);",
            .is = "",
            .where = "fs/fuse",
            .reason = "no function calls fuse_args.end"},
           // Writing fuse_args.end via a char * cast and offsetof.
           {.was = "    ia->args.end = fuse_read_end;\n"
                   "    err = fuse_simple_background(fch, &ia->args, 0);",
            .is = "    *(void **)((char *)&ia->args +\n"
                  "               __builtin_offsetof(struct fuse_args, end)) "
                  "=\n"
                  "        (void *)fuse_read_end;\n"
                  "    err = (int)fuse_simple_request(fch, &ia->args);",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "disallowed pointer cast on tracked type"},
           // Taking offsetof(struct fuse_args, end) via a void * pointer.
           {.was = "    ia->args.end = fuse_read_end;\n"
                   "    err = fuse_simple_background(fch, &ia->args, 0);",
            .is = "    size_t off = __builtin_offsetof(struct fuse_args, end);\n"
                  "    *(void **)((void *)&ia->args + off) = "
                  "(void *)fuse_read_end;\n"
                  "    err = (int)fuse_simple_request(fch, &ia->args);",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "disallowed cast of tracked type to void *"},
           // Casting struct fuse_req * to char *.
           {.was = "clear_bit(FR_PENDING, &req->flags);",
            .is = "char *p = (char *)req; look(p);"
                  " clear_bit(FR_PENDING, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_dev_queue_req",
            .reason = "disallowed pointer cast on tracked type"},
           // Adding a byte offset to a void * cast of struct fuse_io_args.
           {.was = "  if (&ia->n != (void *)0) {}",
            .is = "  ia->tail = ((void *)(ia + 1)) + 8;",
            .where = "fs/fuse/file.c:fuse_retrieve",
            .reason = "disallowed cast of tracked type to void *"},
           // Taking the address of fuse_req.args.
           {.was = "req->args = args;",
            .is = "struct fuse_args **ap = &req->args; *ap = args;",
            .where = "fs/fuse/dev.c:fuse_args_to_req",
            .reason = "takes address of fuse_req.args"},
           // No function attaches arguments to a request.
           {.was = "req->args = args;",
            .is = "",
            .where = "fs/fuse",
            .reason = "no function attaches arguments to a request"},
           // Casting struct fuse_args * to an integer.
           {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
            .is = "    unsigned long addr = (unsigned long)&ia->args;\n"
                  "    (void)addr;\n"
                  "    err = (int)fuse_simple_request(fch, &ia->args);",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "disallowed cast kind on tracked type"},
           // Union holding struct fuse_req.
           {.was = "clear_bit(FR_PENDING, &req->flags);",
            .is = "union { struct fuse_req r; char raw[8]; } u = "
                  "{ .raw = {0} };"
                  " look(&u); clear_bit(FR_PENDING, &req->flags);",
            .where = "fs/fuse",
            .reason = "union  holds a request"},
           // Union with two struct fuse_args members.
           {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
            .is = "    union { struct fuse_args a; struct fuse_args b; } u = "
                  "{ .a = {} };\n"
                  "    err = (int)fuse_simple_request(fch, &u.a);",
            .where = "fs/fuse",
            .reason = "union  has multiple fuse_args members"},
           // Non-zero memset over struct fuse_args.
           {.was = "  memset(&z, 0, sizeof(z));",
            .is = "  memset(&z, 1, sizeof(z));",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "disallowed memset on tracked object"},
           // Union overlapping struct fuse_args.end written before a
           // synchronous send.
           {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
            .is = "    union fuse_args_raw { struct fuse_args a; "
                  "void *raw[3]; };\n"
                  "    union fuse_args_raw *u = kzalloc_noprof(sizeof(*u), "
                  "0);\n"
                  "    if (u) {\n"
                  "      u->raw[1] = (void *)fuse_read_end;\n"
                  "      err = (int)fuse_simple_request(fch, &u->a);\n"
                  "    }",
            .where = "fs/fuse",
            .reason = "union fuse_args_raw has a member that overlaps "
                      "fuse_args.end"},
           // Casting struct fuse_args * to void * then char * + arithmetic.
           {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
            .is = "    void *v = &ia->args;\n"
                  "    *(void **)((char *)v + 8) = (void *)fuse_read_end;\n"
                  "    err = (int)fuse_simple_request(fch, &ia->args);",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "disallowed cast of tracked type to void *"},
           // A global struct fuse_args with a non-null end callback.
           {.was = "static void fuse_release_end(struct fuse_args *args, int "
                   "err) { kfree(args); }",
            .is = "static void fuse_release_end(struct fuse_args *args, int "
                  "err) { kfree(args); }\n"
                  "static struct fuse_args g_args = { .end = fuse_read_end };",
            .where = "fs/fuse/file.c:g_args",
            .reason = "global variable of tracked type"},
           // Pass or return tracked record by value (R0.2).
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "struct fuse_args ret_by_val(void) {\n"
                  "  struct fuse_args a = {}; return a;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:ret_by_val",
            .reason = "returns tracked record by value"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void take_by_val(struct fuse_args a) { (void)a.opcode; }\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:take_by_val",
            .reason = "takes tracked record by value"},
           // Volatile tracked local variable, member, deref, and cast (R0.4).
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void vol_var(void) {\n"
                  "  volatile struct fuse_args a = {}; (void)a.opcode;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:vol_var",
            .reason = "volatile tracked variable"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void vol_member(volatile struct fuse_args *a) {\n"
                  "  (void)a->opcode;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:vol_member",
            .reason = "volatile member access on tracked object"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "volatile struct fuse_args *vol_cast(struct fuse_args *a) {\n"
                  "  return (volatile struct fuse_args *)a;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:vol_cast",
            .reason = "volatile cast on tracked type"},
           // Inline assembly output operand on a tracked variable (R0.4).
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void asm_out(struct fuse_args *a) {\n"
                  "  __asm__ volatile(\"\" : \"=r\"(a));\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:asm_out",
            .reason = "inline assembly on tracked object"},
           // Local callback table holding fuse_iqueue_ops (R0.9).
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void local_fiq_ops(void) {\n"
                  "  struct fuse_iqueue_ops ops = {};\n"
                  "  (void)ops.send_req;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:local_fiq_ops",
            .reason = "local callback table ops"},
           // What TRACE_EVENT writes, of a request that it may change.
           {.was = "TRACE_EVENT(fuse_request_send, (const struct fuse_req "
                   "*req, int err))",
            .is = "#undef TRACE_EVENT\n"
                  "#define TRACE_EVENT(name, params) \\\n"
                  "  void trace_##name params { memset(req, 0, sizeof(*req)); }"
                  "\nTRACE_EVENT(fuse_request_mut, (struct fuse_req *req))\n"
                  "static void trace_fuse_request_send("
                  "const struct fuse_req *req, int err) {}",
            .where = "fs/fuse/dev.c:trace_fuse_request_mut",
            .reason = "memsets a request that others may have"},
           // Opaque slot file->private_data read as two different types.
           {.was = "static int fuse_file_open_cb(struct file *file) {\n"
                   "  struct fuse_file *ff = file->private_data;\n"
                   "  return ff ? 0 : -12;\n"
                   "}",
            .is = "static int fuse_file_open_cb(struct file *file) {\n"
                  "  struct fuse_file *ff = file->private_data;\n"
                  "  struct fuse_io_args *ia = file->private_data;\n"
                  "  return (ff && ia) ? 0 : -12;\n"
                  "}",
            .where = "fs/fuse",
            .reason = "opaque slot file.private_data read as multiple types"},
           // Storing NULL to fuse_args.end is refused.
           {.was = "  if (ask()) fuse_simple_request(fch, &z);",
            .is = "  z.end = (void *)0;\n"
                  "  if (ask()) fuse_simple_request(fch, &z);",
            .where = "fs/fuse/file.c:fuse_read",
            .reason = "sets end to what is no function"},
           // Non-null T_args_owner initializer is refused.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_owner_init(union fuse_file_args *p) {\n"
                  "  struct fuse_file ff = { .args = p }; (void)ff;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_owner_init",
            .reason = "args owner initialised with non-null args"},
           // By-value embedded T_args_owner member access is refused.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "struct owner_box { struct fuse_file ff; };\n"
                  "void bad_embed_owner(struct owner_box *b) {\n"
                  "  if (b->ff.args) {}\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_embed_owner",
            .reason = "by-value embedded args owner owner_box.ff"},
           // Non-lvalue memset, 1-arg memset, volatile end, non-lvalue payload,
           // list_move_tail publish, aliased free-only & unknown-second-arg.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_memset_call(struct fuse_io_args *ia) {\n"
                  "  memset(id_args(&ia->args), 0, sizeof(struct fuse_args));\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_memset_call",
            .reason = "memsets object after async send"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void my_memset(void *p);\n"
                  "void bad_memset_arity(struct fuse_args *a) {\n"
                  "  my_memset(a);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_memset_arity",
            .reason = "memsets with other arguments than memset has"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_vol_end(volatile struct fuse_args *a) {\n"
                  "  a->end = fuse_read_end;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_vol_end",
            .reason = "volatile member access on tracked object"},
           {.was = "  if (&ia->n != (void *)0) {}",
            .is = "  ia->tail = (void *)(id_ia(ia) + 1);",
            .where = "fs/fuse/file.c:fuse_retrieve",
            .reason = "unverified tracked store into void * slot "
                      "fuse_io_args.tail"},
           // Mutating a callback table at runtime.
           {.was = "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .is = "static void mutate_cb(struct fuse_iqueue_ops *ops) {\n"
                  "  ops->send_req = fuse_dev_queue_req;\n"
                  "}\n"
                  "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .where = "fs/fuse/dev.c:mutate_cb",
            .reason = "mutation of callback table field"},
           // Returning a callback table pointer from a function.
           {.was = "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .is = "static const struct fuse_iqueue_ops *leak_ops("
                  "struct fuse_iqueue *fiq) { return fiq->ops; }\n"
                  "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .where = "fs/fuse/dev.c:leak_ops",
            .reason = "returns callback table pointer"},
           // Taking address of tracked pointer field or variable.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void addr_field(struct fuse_file *ff) {\n"
                  "  union fuse_file_args **p = &ff->args; (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:addr_field",
            .reason = "takes address of tracked pointer field fuse_file.args"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void addr_var(struct fuse_args *a) {\n"
                  "  struct fuse_args **p = &a; (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:addr_var",
            .reason = "takes address of tracked pointer variable"},
           // Pointer arithmetic on non-tracked member of tracked struct.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void member_arith(struct fuse_io_args *ia) {\n"
                  "  int *p = &ia->n + 1; (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:member_arith",
            .reason = "pointer arithmetic on member fuse_io_args.n"},
           // Disallowed unary and binary operators on tracked pointer.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void inc_ptr(struct fuse_args *a) { ++a; (void)a; }\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:inc_ptr",
            .reason = "disallowed unary operator on tracked object"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "long sub_ptr(struct fuse_args *a, struct fuse_args *b) {\n"
                  "  return a - b;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:sub_ptr",
            .reason = "disallowed binary operator on tracked object"},
           // Disallowed comma expression on tracked pointer.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_comma(struct fuse_args *a) {\n"
                  "  struct fuse_args *b = (a, a); (void)b;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_comma",
            .reason = "disallowed binary operator on tracked object"},
           // Disallowed address-of on dereferenced tracked pointer.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_addr_deref(struct fuse_args *a) {\n"
                  "  struct fuse_args *b = &(*a); (void)b;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_addr_deref",
            .reason = "disallowed address-of on tracked object"},
           // Disallowed WRITE_ONCE on non-const callback table pointer.
           {.was = "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .is = "struct mut_fiq { struct fuse_iqueue_ops *ops; };\n"
                  "static void bad_wo(struct mut_fiq *f,\n"
                  "                   struct fuse_iqueue_ops *o) {\n"
                  "  WRITE_ONCE(f->ops, o);\n"
                  "}\n"
                  "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .where = "fs/fuse/dev.c:bad_wo",
            .reason = "volatile cast on tracked type"},
           // Unfollowed external call on req inside publisher and funnel.
           {.was = "    list_add_tail(&req->list, &fch->bg_queue);",
            .is = "    look(req); list_add_tail(&req->list, &fch->bg_queue);",
            .where = "fs/fuse/dev.c:fuse_request_queue_background",
            .reason = "gives a struct with a slot to look"},
           {.was = "  set_bit(FR_URING, &req->flags);",
            .is = "  look(req); set_bit(FR_URING, &req->flags);",
            .where = "fs/fuse/dev.c:fuse_uring_queue_bq_req",
            .reason = "gives a struct with a slot to look"},
           {.was = "  fuse_args_to_req(req, args);\n"
                   "  fuse_send_one(&fch->iq, req);",
            .is = "  fuse_args_to_req(req, args);\n"
                  "  look(req);\n"
                  "  fuse_send_one(&fch->iq, req);",
            .where = "fs/fuse/dev.c:fuse_simple_notify_reply",
            .reason = "gives a struct with a slot to look"},
           // Bad statement expressions (non-pointer, incomplete outer, fake
           // list_first_entry_or_null, fake kzalloc_obj, bad ternary, bad WO).
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_se_int(struct fuse_io_args *ia) {\n"
                  "  int x = ({ (void)ia; 0; }); (void)x;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_se_int",
            .reason = "disallowed cast kind on tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_se_incomp(struct fuse_io_args *ia) {\n"
                  "  struct opaque_ext *o = ({\n"
                  "    (struct opaque_ext *)((void *)ia - 0); }); (void)o;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_se_incomp",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_se_mptr_outer(struct fuse_io_args *ia) {\n"
                  "  void *p = (void *)ia;\n"
                  "  struct fuse_io_args *x = ({\n"
                  "    (struct fuse_io_args *)(p - 0); }); (void)x;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_se_mptr_outer",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_void_indirect(struct fuse_args *a,\n"
                  "                       void (*fn)(void *)) {\n"
                  "  fn((void *)a);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_void_indirect",
            .reason = "indirect call on tracked object"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_void_init(struct fuse_args *a) {\n"
                  "  struct { void *p; } s = { .p = (void *)a }; (void)s;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_void_init",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_tail_targets(struct fuse_io_args *ia) {\n"
                  "  if (ask()) look((void *)(ia + 1));\n"
                  "  else ia->next = (void *)(ia + 1);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_tail_targets",
            .reason = "gives an object, or an address in one, to look"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_tail_char(struct fuse_io_args *ia) {\n"
                  "  char *c = (char *)(ia + 1); (void)c;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_tail_char",
            .reason = "disallowed pointer cast on tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_comma_ops(struct fuse_io_args *ia) {\n"
                  "  struct fuse_io_args *p = (ia = ia, ia); (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_comma_ops",
            .reason = "disallowed binary operator on tracked object"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_vol_ptr(void) {\n"
                  "  volatile struct fuse_args *p = (void *)0; (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_vol_ptr",
            .reason = "volatile tracked variable"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_se_lfe_nonnull(struct fuse_io_args *ia) {\n"
                  "  struct fuse_io_args *p = ({ ask() ? ia : ia; }); (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_se_lfe_nonnull",
            .reason = "disallowed ternary on tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_tail_assign_tracked(struct fuse_io_args *ia) {\n"
                  "  ia->next = (void *)(ia + 1);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_tail_assign_tracked",
            .reason = "unverified void * cast to tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_tail_non_assign(struct fuse_io_args *ia) {\n"
                  "  void *p = (void *)(ia + 1);\n"
                  "  if ((void *)(ia + 1) == p) {}\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_tail_non_assign",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_tail_noop_cast(struct fuse_io_args *ia) {\n"
                  "  struct fuse_io_args *p = (struct fuse_io_args *)(ia + 1);\n"
                  "  (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_tail_noop_cast",
            .reason = "disallowed binary operator on tracked object"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_void_assign_direct(struct fuse_io_args *ia) {\n"
                  "  ia->tail = (void *)ia;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_void_assign_direct",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_void_array_init(struct fuse_args *a) {\n"
                  "  void *arr[1] = { (void *)a }; (void)arr;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_void_array_init",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_void_to_cb(void *v) {\n"
                  "  const struct fuse_iqueue_ops *o = v; (void)o;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_void_to_cb",
            .reason = "disallowed pointer cast on tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_pdu_wrong_type(struct io_uring_cmd *cmd) {\n"
                  "  struct fuse_args *a = (struct fuse_args *)&cmd->pdu;\n"
                  "  (void)a;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_pdu_wrong_type",
            .reason = "disallowed pointer cast on tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_end_cmp_and_rhs(struct fuse_args *a) {\n"
                  "  void (*fn)(struct fuse_args *, int);\n"
                  "  if (a->end == (void *)0) fn = a->end;\n"
                  "  (void)fn;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_end_cmp_and_rhs",
            .reason = "disallowed use of fuse_args.end"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_end_rhs_assign(struct fuse_args *a) {\n"
                  "  void (*fn)(struct fuse_args *, int);\n"
                  "  fn = a->end; (void)fn;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_end_rhs_assign",
            .reason = "disallowed use of fuse_args.end"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_vol_void_cast(struct fuse_args *a) {\n"
                  "  volatile void *p = (volatile void *)a; (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_vol_void_cast",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "struct noncb_holder { void (*fn)(struct fuse_io_args *); };\n"
                  "void bad_noncb_indirect(struct noncb_holder *cb,\n"
                  "                        struct fuse_io_args *ia) {\n"
                  "  cb->fn(ia);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_noncb_indirect",
            .reason = "indirect call on tracked object"},
           {.was = "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .is = "static void bad_wo_local(struct fuse_iqueue *fiq) {\n"
                  "  const struct fuse_iqueue_ops lo = {};\n"
                  "  WRITE_ONCE(fiq->ops, &lo);\n"
                  "}\n"
                  "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .where = "fs/fuse/dev.c:bad_wo_local",
            .reason = "local callback table lo"},
           {.was = "    req->args->end(req->args, req->out.error);",
            .is = "    { struct { struct fuse_args a; } h = {};\n"
                  "      h.a.end(&h.a, 0); }",
            .where = "fs/fuse/dev.c:fuse_request_end",
            .reason = "calls end without a known fuse_req"},
           {.was = "static int fuse_dev_open(struct file *file) {\n"
                   "  struct fuse_dev *fud = kzalloc_noprof(sizeof(*fud), 0);\n"
                   "  return fuse_dev_open_helper(file, fud);\n"
                   "}",
            .is = "static int fuse_dev_open(struct file *file) {\n"
                  "  struct fuse_dev *fud = kzalloc_noprof(sizeof(*fud), 0);\n"
                  "  if (ask()) file->private_data = (void *)0;\n"
                  "  return fuse_dev_open_helper(file, fud);\n"
                  "}\n"
                  "int ext_fud_store(struct file *file, struct fuse_dev *fud) {\n"
                  "  return fuse_dev_open_helper(file, fud);\n"
                  "}",
            .where = "fs/fuse/dev.c:fuse_dev_open_helper",
            .reason = "incompatible store into opaque slot file.private_data"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_se_uninit_mptr(void) {\n"
                  "  struct fuse_io_args *x = ({\n"
                  "    void *p; (struct fuse_io_args *)(p - 0); });\n"
                  "  if (x) {}\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_se_uninit_mptr",
            .reason = "unverified void * cast to tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_opaque_dblptr(struct file *file) {\n"
                  "  struct fuse_file **pp = file->private_data;\n"
                  "  if (pp) {}\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_opaque_dblptr",
            .reason = "unverified void * cast to tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_opaque_int_store(struct file *file, int *ip) {\n"
                  "  file->private_data = ip;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_opaque_int_store",
            .reason = "incompatible store into opaque slot "
                      "file.private_data"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "int ret_nz_unpub(struct fuse_req *req,\n"
                  "                 struct fuse_chan *fch) {\n"
                  "  if (ask()) return -1;\n"
                  "  list_add_tail(&req->list, &fch->bg_queue);\n"
                  "  return 1;\n"
                  "}\n"
                  "void bad_return_null_or_ext(struct fuse_chan *fch) {\n"
                  "  struct fuse_args *ext_a(void);\n"
                  "  struct fuse_args *p = ext_a(); (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_return_null_or_ext",
            .reason = "gives an object, or an address in one, to ext_a"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_se_alloc1(void (*fn)(void)) {\n"
                  "  struct fuse_args *a = ({ fn(); kzalloc_noprof(sizeof(*a), 0); });\n"
                  "  (void)a;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_se_alloc1",
            .reason = "unverified void * cast to tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void *ext_ptr_fn(void);\n"
                  "void bad_se_alloc2(struct fuse_args *in) {\n"
                  "  struct fuse_args *a = ({ look(in); ext_ptr_fn();\n"
                  "    kzalloc_noprof(sizeof(*a), 0); }); (void)a;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_se_alloc2",
            .reason = "unverified void * cast to tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_se_alloc3(void) {\n"
                  "  void *ext_ptr_fn(void);\n"
                  "  struct fuse_args *a = ({ ext_ptr_fn();\n"
                  "    kzalloc_noprof(sizeof(*a), 0); }); (void)a;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_se_alloc3",
            .reason = "unverified void * cast to tracked type"},
           {.was = "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .is = "static void bad_wo_null(struct fuse_iqueue *fiq) {\n"
                  "  WRITE_ONCE(fiq->ops, (const struct fuse_iqueue_ops *)0);\n"
                  "}\n"
                  "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .where = "fs/fuse/dev.c:bad_wo_null",
            .reason = "volatile cast on tracked type"},
           {.was = "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .is = "static void bad_wo_nonconst(struct fuse_iqueue *fiq,\n"
                  "                            struct fuse_iqueue_ops *ops) {\n"
                  "  WRITE_ONCE(fiq->ops, ops);\n"
                  "}\n"
                  "static void fuse_install_fiq_ops(struct fuse_iqueue *fiq) {",
            .where = "fs/fuse/dev.c:bad_wo_nonconst",
            .reason = "volatile cast on tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_container_nonptr(void) {\n"
                  "  struct fuse_io_args *x = ({\n"
                  "    long m = 0;\n"
                  "    (struct fuse_io_args *)((char *)m - 0); });\n"
                  "  (void)x;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_container_nonptr",
            .reason = "disallowed pointer cast on tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "struct cb_void_ops {\n"
                  "  void (*send_req)(struct fuse_req *req);\n"
                  "  void (*aux)(void *p);\n"
                  "};\n"
                  "void bad_cb_void_arg(const struct cb_void_ops *ops,\n"
                  "                     struct fuse_args *a) {\n"
                  "  ops->aux((void *)a);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_cb_void_arg",
            .reason = "disallowed cast of tracked type to void *"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_kfree_tail(struct fuse_io_args *ia) {\n"
                  "  kfree((void *)(ia + 1));\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_kfree_tail",
            .reason = "disallowed binary operator on tracked object"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_comma_stmt(struct fuse_io_args *ia) {\n"
                  "  struct fuse_io_args *p = (({ ; ia; }), ia); (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_comma_stmt",
            .reason = "disallowed binary operator on tracked object"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_comma_cmp(struct fuse_io_args *ia) {\n"
                  "  struct fuse_io_args *p = (ia == ia, ia); (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_comma_cmp",
            .reason = "disallowed binary operator on tracked object"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_void_ind_ret(void *(*fp)(void)) {\n"
                  "  struct fuse_args *p = fp(); (void)p;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_void_ind_ret",
            .reason = "unverified void * cast to tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void *ext_void_fn(void);\n"
                  "void bad_void_direct_ret(void) {\n"
                  "  struct fuse_args *p = ext_void_fn();\n"
                  "  if (p) {}\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_void_direct_ret",
            .reason = "unverified void * cast to tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_extern_void_param(void *p) {\n"
                  "  struct fuse_args *a = p; (void)a;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_extern_void_param",
            .reason = "unverified void * cast to tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_opaque_ulong_store(struct file *file) {\n"
                  "  file->private_data = (void *)1UL;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_opaque_ulong_store",
            .reason = "incompatible store into opaque slot "
                      "file.private_data"},
           {.was = "  struct fuse_req *req = kmem_cache_alloc_noprof(\n"
                   "      fch->cache, flags | +(1U << ___GFP_ZERO_BIT));",
            .is = "  struct fuse_req *req = ({ (void)0;\n"
                  "    give(sizeof(*req)); });",
            .where = "fs/fuse/dev.c:fuse_request_alloc",
            .reason = "unverified void * cast to tracked type"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_kmalloc_se(struct fuse_chan *fch) {\n"
                  "  struct fuse_io_args *ia = ({ (void)0;\n"
                  "    kmalloc_noprof(sizeof(*ia), 0); });\n"
                  "  if (ia) fuse_simple_request(fch, &ia->args);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_kmalloc_se",
            .reason = "may pass armed or unknown end to"},
           // As fuse_direct_io. That `size` is no negative number is not
           // derived.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = ""
                  "static long send_io(struct fuse_chan *fch,\n"
                  "                    struct fuse_io_priv *io,\n"
                  "                    struct fuse_io_args *ia,\n"
                  "                    unsigned long size) {\n"
                  "  if (io->async) {\n"
                  "    int err;\n"
                  "    ia->args.end = fuse_read_end;\n"
                  "    err = fuse_simple_background(fch, &ia->args, 0);\n"
                  "    if (err) fuse_read_end(&ia->args, err);\n"
                  "    return size;\n"
                  "  }\n"
                  "  return fuse_simple_request(fch, &ia->args);\n"
                  "}\n"
                  "void bad_direct_io(struct fuse_chan *fch,\n"
                  "                   struct fuse_io_priv *io,\n"
                  "                   unsigned long size) {\n"
                  "  struct fuse_io_args *ia = fuse_io_alloc();\n"
                  "  long nres;\n"
                  "  if (!ia) return;\n"
                  "  nres = send_io(fch, io, ia, size);\n"
                  "  if (!io->async || nres < 0) kfree(ia);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_direct_io",
            .reason = "frees object after async send"},
           // Of the stack, as what is freed.
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_stack_async(struct fuse_chan *fch) {\n"
                  "  struct fuse_args a = {};\n"
                  "  a.end = fuse_read_end;\n"
                  "  fuse_simple_background(fch, &a, 0);\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_stack_async",
            .reason = "loses arguments of its stack that a request points to"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_stack_loop(struct fuse_chan *fch) {\n"
                  "  while (ask()) {\n"
                  "    struct fuse_args a = {};\n"
                  "    a.end = fuse_read_end;\n"
                  "    if (!fuse_simple_background(fch, &a, 0)) continue;\n"
                  "    return;\n"
                  "  }\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_stack_loop",
            .reason = "loses arguments of its stack that a request points to"},
           {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
            .is = "void bad_arm_id_ff(struct fuse_file *ff) {\n"
                  "  id_ff(ff)->args->release_args.args.end = fuse_release_end;\n"
                  "}\n"
                  "void fuse_retrieve(struct fuse_chan *fch) {",
            .where = "fs/fuse/file.c:bad_arm_id_ff",
            .reason = "sets end of arguments that others may have"},
       }));

// Code that ends, sends or frees what it may not, in ways that a path could
// lose sight of.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    LostSight, AddedCodeTest,
    ::testing::ValuesIn(std::vector<AddedCode>{
        {.code = R"(static void given_end(struct fuse_args *args, int err) { kfree(args); }
void (*gives_end(struct fuse_chan *fch))(struct fuse_args *, int) {
  struct fuse_args *args = kzalloc_noprof(sizeof(*args), 0);
  if (!args) return (void *)0;
  args->end = given_end;
  fuse_simple_background(fch, args, 0);
  return given_end;
})",
         .where = "fs/fuse/file.c:given_end",
         .reason = "frees arguments that may be sent"},
        {.code = R"(struct fuse_arg { unsigned size; void *value; };
void frees_as_other(void) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.in_args[0].size = sizeof(ia->n);
  ia->args.in_args[0].value = &ia->n;
  struct fuse_arg *in = (struct fuse_arg *)ia->args.in_args;
  kfree(in->value);
})",
         .where = "fs/fuse/file.c:frees_as_other",
         .reason = "frees what may be arguments"},
        {.code = R"(void heads_when_sent(struct fuse_chan *fch) {
  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);
  struct fuse_writepage_args *two = fuse_writepage_args_setup(fch);
  if (!wpa || !two) return;
  if (fuse_simple_background(fch, &wpa->ia.args, 0)) return;
  list_add_tail(&two->list, &wpa->list);
})",
         .where = "fs/fuse/file.c:heads_when_sent",
         .reason = "puts arguments in a list that may be sent already"},
        {.code = R"(void frees_tail(struct fuse_io_args *ia) { kfree(ia->tail); })",
         .where = "fs/fuse/file.c:frees_tail",
         .reason = "frees what may be arguments"},
        {.code = R"(void frees_in_arg(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.in_args[0].size = sizeof(ia->n);
  ia->args.in_args[0].value = &ia->n;
  kfree(ia->args.in_args[0].value);
})",
         .where = "fs/fuse/file.c:frees_in_arg",
         .reason = "frees what may be arguments"},
        {.code = R"(void keeps_by_pointer(void **at) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (ia) *at = ia;
})",
         .where = "fs/fuse/file.c:keeps_by_pointer",
         .reason = "disallowed cast of tracked type to void *"},
        {.code = R"(void takes_back_others(struct fuse_req *req) { req->args = (void *)0; })",
         .where = "fs/fuse/file.c:takes_back_others",
         .reason = "attaches args to non-fresh req or wrong args"},
        {.code = R"(struct two_requests { struct fuse_req a, b; };
void two_requests(struct fuse_chan *fch) {
  struct two_requests *r = kzalloc_noprof(sizeof(*r), 0);
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!r || !ia) return;
  r->a.args = &ia->args;
  r->b.args = (void *)0;
  kfree(ia);
})",
         .where = "fs/fuse/file.c:two_requests",
         .reason = "sends one of more arguments in a struct"},
        {.code = R"(void kvfree(const void *p);
void frees_by_other(struct fuse_req *req) { kvfree(req->args); })",
         .where = "fs/fuse/file.c:frees_by_other",
         .reason = "gives an object, or an address in one, to kvfree"},
        {.code = R"(void ends_another_s(struct fuse_req *one, struct fuse_req *two) {
  if (test_and_set_bit(FR_FINISHED, &one->flags)) return;
  one->args->end(two->args, 0);
})",
         .where = "fs/fuse/file.c:ends_another_s",
         .reason = "calls end with other arguments"},
        {.code = R"(void sent_and_kept(struct fuse_chan *fch, struct list_head *h) {
  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);
  if (!wpa) return;
  if (!fuse_simple_background(fch, &wpa->ia.args, 0)) keep_in(&wpa->list, h);
})",
         .where = "fs/fuse/file.c:sent_and_kept",
         .reason = "puts arguments in a list that may be sent already"},
        {.code = R"(void sent_as_head(struct fuse_chan *fch, struct list_head *h) {
  struct fuse_writepage_args *wpa = fuse_writepage_args_setup(fch);
  if (!wpa) return;
  if (!fuse_simple_background(fch, &wpa->ia.args, 0)) list_add_tail(h, &wpa->list);
})",
         .where = "fs/fuse/file.c:sent_as_head",
         .reason = "puts arguments in a list that may be sent already"},
        {.code = R"(void put_own(struct fuse_chan *fch) {
  struct fuse_file *ff = fuse_file_alloc(fch);
  if (!ff) return;
  struct fuse_args *args = &ff->args->release_args.args;
  args->end = fuse_release_end;
  if (fuse_simple_background(fch, args, 0)) return;
  fuse_file_put(ff, 0);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        {.code = R"(void after_init(struct fuse_chan *fch) {
  struct fuse_writepage_args *wpa = kzalloc_noprof(sizeof(*wpa), 0);
  if (!wpa) return;
  INIT_LIST_HEAD(&wpa->list);
  wpa->ia.args.end = fuse_read_end;
  if (!wpa->list.next) return;
  fuse_simple_background(fch, &wpa->ia.args, 0);
  fuse_simple_background(fch, &wpa->ia.args, 0);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        {.code = R"(void after_add(struct fuse_chan *fch, struct list_head *one) {
  struct fuse_writepage_args *wpa = kzalloc_noprof(sizeof(*wpa), 0);
  if (!wpa) return;
  list_add_tail(one, &wpa->list);
  wpa->ia.args.end = fuse_read_end;
  if (!wpa->list.next) return;
  fuse_simple_background(fch, &wpa->ia.args, 0);
  fuse_simple_background(fch, &wpa->ia.args, 0);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        {.code = R"(struct pair { struct fuse_io_args a, b; };
void two_in_one(struct fuse_chan *fch) {
  struct pair *p = kzalloc_noprof(sizeof(*p), 0);
  struct fuse_io_args *one = fuse_io_alloc();
  struct fuse_io_args *two = fuse_io_alloc();
  if (!p || !one || !two) return;
  one->args.end = fuse_read_end;
  two->args.end = fuse_read_end;
  p->a.next = one;
  p->b.next = two;
  fuse_simple_background(fch, &p->a.next->args, 0);
  fuse_simple_background(fch, &one->args, 0);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        {.code = R"(struct pair { struct fuse_io_args a, b; };
void clears_one_of_two(struct fuse_chan *fch) {
  struct pair *p = kzalloc_noprof(sizeof(*p), 0);
  if (!p) return;
  p->a.args.end = fuse_read_end;
  memset(&p->b.args, 0, sizeof(p->b.args));
  fuse_simple_background(fch, &p->a.args, 0);
  kfree(p);
})",
         .where = "fs/fuse/file.c:clears_one_of_two",
         .reason = "frees object after async send"},
        {.code = R"(void frees_of_request(struct fuse_req *req) { kfree(req->args); })",
         .where = "fs/fuse/file.c:frees_of_request",
         .reason = "frees arguments that may be sent"},
        {.code = R"(void frees_by_field(struct fuse_chan *fch, struct fuse_io_args *to) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.end = fuse_read_end;
  if (fuse_simple_background(fch, &ia->args, 0)) return;
  to->next = ia;
  kfree(to->next);
})",
         .where = "fs/fuse/file.c:frees_by_field",
         .reason = "frees arguments that may be sent"},
        {.code = R"(void memsets_part(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  struct fuse_io_args *two = fuse_io_alloc();
  if (!ia || !two) return;
  ia->next = two;
  two->args.end = fuse_read_end;
  if (fuse_simple_background(fch, &two->args, 0)) return;
  memset(&ia->args, 0, sizeof(ia->args));
  kfree(ia->next);
})",
         .where = "fs/fuse/file.c:memsets_part",
         .reason = "frees object after async send"},
        {.code = R"(static void next_end(struct fuse_args *args, int err) {
  struct fuse_io_args *ia = container_of(args, struct fuse_io_args, args);
  kfree(ia->next);
  kfree(ia);
}
void sends_both(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  struct fuse_io_args *two = fuse_io_alloc();
  if (!ia || !two) return;
  ia->next = two;
  ia->args.end = next_end;
  two->args.end = fuse_read_end;
  if (fuse_simple_background(fch, &ia->args, 0)) return;
  fuse_simple_background(fch, &two->args, 0);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        {.code = R"(static struct fuse_chan *let_go_chan;
static void sends_as_it_ends(int *held) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.end = fuse_read_end;
  fuse_simple_background(let_go_chan, &ia->args, 0);
  fuse_simple_background(let_go_chan, &ia->args, 0);
}
void holds_it(void) { int held __attribute__((cleanup(sends_as_it_ends))) = 1; })",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        {.code = R"(static void sends_none(struct fuse_chan *fch, struct fuse_args *args) {}
static void sends_it(struct fuse_chan *fch, struct fuse_args *args) {
  args->end = fuse_read_end;
  fuse_simple_background(fch, args, 0);
}
static const struct {
  void (*send)(struct fuse_chan *, struct fuse_args *);
  struct { void (*send)(struct fuse_chan *, struct fuse_args *); } in;
} by_ops = { .send = sends_none, .in = { .send = sends_it } };
void rightly(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (ia) sends_it(fch, &ia->args);
}
void by_inner(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  by_ops.in.send(fch, &ia->args);
  kfree(ia);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        {.code = R"(void takes_back_args(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (!ia || IS_ERR(req)) return;
  req->args = &ia->args;
  req->args = (void *)0;
  ia->args.end = fuse_read_end;
  if (req->args) return;
  fuse_simple_background(fch, &ia->args, 0);
  fuse_simple_background(fch, &ia->args, 0);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        {.code = R"(void takes_and_sets(struct list_head *h) {
  struct fuse_writepage_args *w =
      list_first_entry_or_null(h, struct fuse_writepage_args, list);
  if (!w) return;
  list_del_init(&w->list);
  w->ia.args.abort_on_kill = 1;
  list_add_tail(&w->list, h);
}
void sets_a_flag_listed(struct fuse_chan *fch, struct list_head *h) {
  struct fuse_writepage_args *wpa = kzalloc_noprof(sizeof(*wpa), 0);
  if (!wpa) return;
  list_add_tail(&wpa->list, h);
  if (!wpa->ia.args.abort_on_kill) return;
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.end = fuse_read_end;
  fuse_simple_background(fch, &ia->args, 0);
  fuse_simple_background(fch, &ia->args, 0);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        {.code = R"(struct outer_wpa { int n; struct fuse_writepage_args in; };
void takes_as_outer(struct fuse_chan *fch, struct list_head *h) {
  struct fuse_writepage_args *w =
      list_first_entry_or_null(h, struct fuse_writepage_args, list);
  struct outer_wpa *o = list_first_entry_or_null(h, struct outer_wpa, in.list);
  if (!w || !o) return;
  list_del_init(&w->list);
  w->ia.args.end = fuse_read_end;
  fuse_simple_background(fch, &w->ia.args, 0);
  list_del_init(&o->in.list);
  o->in.ia.args.end = fuse_read_end;
  fuse_simple_background(fch, &o->in.ia.args, 0);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        {.code = R"(void frees_in_sent(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.in_args[0].size = sizeof(ia->n);
  ia->args.in_args[0].value = &ia->n;
  ia->args.end = fuse_read_end;
  if (fuse_simple_background(fch, &ia->args, 0)) return;
  kfree(ia->args.in_args[0].value);
})",
         .where = "fs/fuse/file.c:frees_in_sent",
         .reason = "frees what may be arguments"},
        {.code = R"(void frees_of_in_arg(struct fuse_in_arg *in,
                                  struct fuse_io_args *ia) {
  in->size = sizeof(ia->n);
  in->value = &ia->n;
  kfree(in->value);
})",
         .where = "fs/fuse/file.c:frees_of_in_arg",
         .reason = "frees what may be arguments"},
        {.code = R"(void puts_it(struct fuse_in_arg *in, struct fuse_io_args *ia) {
  in->size = sizeof(ia->n);
  in->value = &ia->n;
}
void frees_it(struct fuse_in_arg *in) { kfree(in->value); })",
         .where = "fs/fuse/file.c:frees_it",
         .reason = "frees what may be arguments"},
        {.code = R"(void kvfree(const void *p);
void frees_it_by_other(struct fuse_in_arg *in) { kvfree(in->value); })",
         .where = "fs/fuse/file.c:frees_it_by_other",
         .reason = "gives what may be arguments to kvfree"},
        {.code = R"(static struct fuse_in_arg kept;
void by_global(struct fuse_io_args *ia) {
  kept.size = sizeof(ia->n);
  kept.value = &ia->n;
  kfree(kept.value);
})",
         .where = "fs/fuse/file.c:by_global",
         .reason = "frees what may be arguments"},
        {.code = R"(struct fuse_arg { unsigned size; void *value; };
void by_out_arg(struct fuse_in_arg *in, struct fuse_io_args *ia) {
  in->size = sizeof(ia->n);
  in->value = &ia->n;
  struct fuse_arg *out = (struct fuse_arg *)in;
  kfree(out->value);
})",
         .where = "fs/fuse/file.c:by_out_arg",
         .reason = "frees what may be arguments"},
        {.code = R"(struct in_holder { int n; struct fuse_args args; int *p; };
struct holds { int *q; };
void moves(struct in_holder *o, struct holds *h) {
  o->p = &o->n;
  h->q = o->p;
  kfree(h->q);
})",
         .where = "fs/fuse/file.c:moves",
         .reason = "puts an address in arguments in in_holder.p"},
        {.code = R"(struct keeps { void *q; };
void moves_value(struct fuse_in_arg *in, struct keeps *to) { to->q = (void *)in->value; })",
         .where = "fs/fuse/file.c:moves_value",
         .reason = "puts an address in arguments in keeps.q"},
        {.code = R"(struct led { struct fuse_in_arg in; struct fuse_args args; };
struct points { struct fuse_in_arg *q; };
void by_slot(struct led *o, struct points *to) { to->q = &o->in; })",
         .where = "fs/fuse/file.c:by_slot",
         .reason = "puts an address in arguments in points.q"},
        {.code = R"(void frees_slot(struct fuse_in_arg *in) { kfree(in); })",
         .where = "fs/fuse/file.c:frees_slot",
         .reason = "frees what may be arguments"},
        {.code = R"(void copies(struct fuse_in_arg *in) {
  struct fuse_in_arg c = *in;
  kfree(c.value);
})",
         .where = "fs/fuse/file.c:copies",
         .reason = "copies what may be an address in arguments"},
        {.code = R"(static struct fuse_in_arg copied;
void copies_global(void) {
  struct fuse_in_arg c;
  c = copied;
  kfree(c.value);
})",
         .where = "fs/fuse/file.c:copies_global",
         .reason = "copies what may be an address in arguments"},
        {.code = R"(void copies_own(void) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.in_args[0].size = sizeof(ia->n);
  ia->args.in_args[0].value = &ia->n;
  struct fuse_in_arg c = ia->args.in_args[0];
  kfree(c.value);
})",
         .where = "fs/fuse/file.c:copies_own",
         .reason = "copies what may be an address in arguments"},
        {.code = R"(static void *kept_value;
void to_global(struct fuse_in_arg *in) { kept_value = (void *)in->value; }
void of_global(void) { kfree(kept_value); })",
         .where = "fs/fuse/file.c:of_global",
         .reason = "frees what may be arguments"},
        {.code = R"(void to_pointer(void **at, struct fuse_in_arg *in) { *at = (void *)in->value; }
void of_pointer(void **at) { kfree(*at); })",
         .where = "fs/fuse/file.c:of_pointer",
         .reason = "frees what may be arguments"},
        {.code = R"(void to_chars(char **at, struct fuse_in_arg *in) { *at = (char *)in->value; })",
         .where = "fs/fuse/file.c:to_chars",
         .reason = "loses sight of what may be arguments"},
        {.code = R"(struct cbs { void (*fn)(const void *); };
static void frees_any(const void *p) { kfree(p); }
void sets_fn(struct cbs *c) { c->fn = frees_any; }
void calls_fn(struct cbs *c, struct fuse_in_arg *in) { c->fn(in->value); })",
         .where = "fs/fuse/file.c:calls_fn",
         .reason = "loses sight of what may be arguments"},
        {.code = R"(void by_number(struct fuse_in_arg *in) { kfree((void *)(unsigned long)in->value); })",
         .where = "fs/fuse/file.c:by_number",
         .reason = "loses sight of what may be arguments"},
        {.code = R"(void copies_bytes(struct fuse_in_arg *in) {
  struct fuse_in_arg c;
  memcpy(&c, in, sizeof(c));
  kfree(c.value);
})",
         .where = "fs/fuse/file.c:copies_bytes",
         .reason = "gives what may be arguments to memcpy"},
        // Who copies the bytes that it leads to, and goes on behind them.
        {.code = R"(static void copies_some(char *buf, void **val, unsigned *size) {
  memcpy(buf, *val, *size);
  *val += *size;
}
void copies_all(struct fuse_in_arg *in, char *buf) {
  void *value = (void *)in->value;
  copies_some(buf, &value, &in->size);
  const void *at = in->value;
  at++;
  memcpy(buf, at + 1, 1);
})"},
        // A field that is no slot has no such address, also by READ_ONCE.
        {.code = R"(struct says { void *what; };
unsigned long asks_once(struct says *says) {
  return (unsigned long)*(void *const volatile *)&says->what & 1;
})"},
        {.code = R"(struct asked { void *what; };
unsigned long asks_half(struct asked *asked, struct fuse_args *args) {
  if (args->force) return 0;
  struct asked *none = (void *)0;
  if (ask()) none->what += 1;
  asked->what += 1;
  return (int)ask();
}
void frees_new_slot(void) {
  struct fuse_in_arg *in = kzalloc_noprof(sizeof(*in), 0);
  kfree(in);
})"},
        {.code = R"(static struct fuse_in_arg kept_once;
void global_once(void) {
  kfree(*(const void *const volatile *)&kept_once.value);
})",
         .where = "fs/fuse/file.c:global_once",
         .reason = "frees what may be arguments"},
        {.code = R"(struct keeps { void *q; };
void once_stores(struct keeps *to, struct fuse_in_arg *in) {
  *(void *volatile *)&to->q = (void *)in->value;
  kfree(to->q);
})",
         .where = "fs/fuse/file.c:once_stores",
         .reason = "puts an address in arguments in keeps.q"},
        {.code = R"(struct keeps { void *q; };
void at_field(struct keeps *to, struct fuse_in_arg *in) {
  void **at = &to->q;
  *at = (void *)in->value;
  kfree(to->q);
})",
         .where = "fs/fuse/file.c:at_field",
         .reason = "loses sight of what may be arguments"},
        {.code = R"(void frees_copied(struct fuse_in_arg *in, char *b) {
  kfree(memcpy((void *)in->value, b, 1));
})",
         .where = "fs/fuse/file.c:frees_copied",
         .reason = "frees what may be arguments"},
        {.code = R"(void frees_filled(struct fuse_in_arg *in) {
  kfree(memset((void *)in->value, 0, 1));
})",
         .where = "fs/fuse/file.c:frees_filled",
         .reason = "frees what may be arguments"},
        {.code = R"(struct keeps { void *q; };
static struct fuse_in_arg kept_bytes;
void copies_address(struct fuse_io_args *ia, struct keeps *to) {
  kept_bytes.size = sizeof(ia->n);
  kept_bytes.value = &ia->n;
  memcpy(&to->q, &kept_bytes.value, sizeof(void *));
  kfree(to->q);
})",
         .where = "fs/fuse/file.c:copies_address",
         .reason = "looks at what may be arguments as another type"},
        {.code = R"(void as_chars(struct fuse_in_arg *in) {
  kfree(*(char *const *)&in->value);
})",
         .where = "fs/fuse/file.c:as_chars",
         .reason = "looks at what may be arguments as another type"},
        {.code = R"(void at_as_chars(void **at, struct fuse_in_arg *in) {
  *at = (void *)in->value;
  kfree(*(char **)at);
})",
         .where = "fs/fuse/file.c:at_as_chars",
         .reason = "looks at what may be arguments as another type"},
        {.code = R"(void at_param(void *p, struct fuse_in_arg *in) {
  void **at = &p;
  *at = (void *)in->value;
  kfree(p);
})",
         .where = "fs/fuse/file.c:at_param",
         .reason = "loses sight of what may be arguments"},
        {.code = R"(struct both { union { void *v; char *c; }; struct fuse_args args; int n; };
void by_union(struct both *b) {
  b->v = &b->n;
  kfree(b->c);
})",
         .where = "fs/fuse/file.c:by_union",
         .reason = "stores address of member both.n"},
        {.code = R"(struct over { unsigned size; char *v; };
void overlays(struct fuse_in_arg *in) {
  kfree(((struct over *)in)->v);
})",
         .where = "fs/fuse/file.c:overlays",
         .reason = "looks at what may be arguments as another type"},
        {.code = R"(void slot_as_chars(struct fuse_in_arg *in) {
  kfree(((char **)in)[1]);
})",
         .where = "fs/fuse/file.c:slot_as_chars",
         .reason = "looks at what may be arguments as another type"},
        {.code = R"(struct keeps { void *q; };
void inits(struct fuse_in_arg *in) {
  struct keeps k = {.q = (void *)in->value};
  kfree(k.q);
})",
         .where = "fs/fuse/file.c:inits",
         .reason = "puts an address in arguments in keeps.q"},
        {.code = R"(void in_array(struct fuse_in_arg *in) {
  void *two[2];
  two[0] = (void *)in->value;
  kfree(two[0]);
})",
         .where = "fs/fuse/file.c:in_array",
         .reason = "loses sight of what may be arguments"},
        {.code = R"(struct keeps { void *q; };
void in_literal(struct fuse_in_arg *in) {
  struct keeps *k = &(struct keeps){.q = (void *)in->value};
  kfree(k->q);
})",
         .where = "fs/fuse/file.c:in_literal",
         .reason = "loses sight of what may be arguments"},
        {.code = R"(void by_void(struct fuse_in_arg *in) {
  void *at = (void *)&in->value;
  kfree(*(char **)at);
})",
         .where = "fs/fuse/file.c:by_void",
         .reason = "looks at what may be arguments as another type"},
        {.code = R"(struct over { unsigned size; char *v; };
static struct fuse_in_arg kept_over;
void global_overlay(void) {
  kfree(((struct over *)&kept_over)->v);
})",
         .where = "fs/fuse/file.c:global_overlay",
         .reason = "looks at what may be arguments as another type"},
        {.code = R"(struct keeps { void *q; };
void copies_far(struct keeps *to, void **from) {
  memcpy(&to->q, from, sizeof(void *));
  kfree(to->q);
})",
         .where = "fs/fuse/file.c:copies_far",
         .reason = "looks at what may be arguments as another type"},
        {.code = R"(struct keeps { void *q; };
void by_double(struct keeps *to, struct fuse_in_arg *in) {
  void *volatile *at = (void *volatile *)&to->q;
  *at = (void *)in->value;
  kfree(to->q);
})",
         .where = "fs/fuse/file.c:by_double",
         .reason = "loses sight of what may be arguments"},
        {.code = R"(struct asked { void *what; };
void *asks_as_folio(struct asked *asked) {
  return *(struct folio **)&asked->what;
})",
         .where = "fs/fuse/file.c:asks_as_folio",
         .reason = "looks at what may be arguments as another type"},
        {.code = R"(static void sets_by_address(int held, struct fuse_args *args) {
  int *at = &held;
  *at = 1;
  if (held) args->end(args, 0);
}
void calls_sets(struct fuse_args *args) {
  if (!args->end) return;
  args->end(args, 0);
  sets_by_address(0, args);
})",
         .where = "fs/fuse/file.c:sets_by_address",
         .reason = "calls end without a known fuse_req"},
        {.code = R"(static void back_to_args(void *p) {
  void **at = &p;
  struct fuse_args *args = *at;
  args->end = 0;
}
void gives_args(struct fuse_args *args) { back_to_args(args); })",
         .where = "fs/fuse/file.c:back_to_args",
         .reason = "unverified void * cast to tracked type"},
        {.code = R"(static void param_to_args(void *p) {
  void **at = &p;
  *at = 0;
  struct fuse_args *args = p;
  args->end = 0;
}
void gives_param(struct fuse_args *args) { param_to_args(args); })",
         .where = "fs/fuse/file.c:param_to_args",
         .reason = "sets end to what is no function"},
        {.code = R"(static void fills_param(void *p, struct fuse_in_arg *in) {
  void **at = &p;
  struct fuse_in_arg *slot = *at;
  slot->value = in->value;
}
void frees_by_param(struct fuse_in_arg *in) {
  struct fuse_in_arg *own = kzalloc_noprof(sizeof(*own), 0);
  fills_param(own, in);
  kfree(own->value);
})",
         .where = "fs/fuse/file.c:frees_by_param",
         .reason = "frees what may be arguments"},
        {.code = R"(void frees_of_two(struct fuse_in_arg *in) {
  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);
  if (!ia) return;
  ia->args.in_args[0].value = in->value;
  kfree(ia->args.in_args[0].value);
})",
         .where = "fs/fuse/file.c:frees_of_two",
         .reason = "frees what may be arguments"},
        {.code = R"(void frees_asked(struct fuse_io_args *two) {
  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);
  if (!ia) return;
  ia->args.in_args[0].size = sizeof(two->n);
  ia->args.in_args[0].value = &two->n;
  if (ia->args.in_args[0].value) kfree(ia->args.in_args[0].value);
})",
         .where = "fs/fuse/file.c:frees_asked",
         .reason = "frees what may be arguments"},
        {.code = R"(void copies_asked(struct fuse_io_args *two) {
  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);
  if (!ia) return;
  ia->args.in_args[0].size = sizeof(two->n);
  ia->args.in_args[0].value = &two->n;
  if (!ia->args.in_args[0].value) return;
  struct fuse_in_arg one = ia->args.in_args[0];
  kfree(one.value);
})",
         .where = "fs/fuse/file.c:copies_asked",
         .reason = "copies what may be an address in arguments"},
        {.code = R"(void frees_after_other(struct fuse_io_args *two, const void *p) {
  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);
  if (!ia) return;
  ia->args.in_args[0].size = sizeof(two->n);
  ia->args.in_args[0].value = &two->n;
  if (!ia->args.in_args[0].value) return;
  ia->args.in_args[1].value = p;
  kfree(ia->args.in_args[0].value);
})",
         .where = "fs/fuse/file.c:frees_after_other",
         .reason = "frees what may be arguments"},
        {.code = R"(void slot_once(struct fuse_in_arg *in) {
  kfree(*(const void *const volatile *)&in->value);
})",
         .where = "fs/fuse/file.c:slot_once",
         .reason = "frees what may be arguments"},
        {.code = R"(struct own { int n; struct fuse_args args; int *p; };
static void own_end(struct fuse_args *args, int err) {
  struct own *o = container_of(args, struct own, args);
  kfree(o);
}
void frees_own(struct fuse_chan *fch) {
  struct own *o = kzalloc_noprof(sizeof(*o), 0);
  if (!o) return;
  o->p = &o->n;
  o->args.end = own_end;
  if (fuse_simple_background(fch, &o->args, 0)) return;
  kfree(o->p);
})",
         .where = "fs/fuse/file.c:frees_own",
         .reason = "puts an address in arguments in own.p"},
        // The second of two fields has a function that ran with others.
        {.code = R"(struct two_ops { struct iomap_read_ops a, b; };
static void sends_twice(struct iomap_read_folio_ctx *ctx) {
  struct fuse_fill_read_data *d = ctx->read_ctx;
  if (!d->ia || !d->ia2) return;
  d->ia->args.end = fuse_read_end;
  fuse_simple_background(d->fch, &d->ia->args, 0);
  fuse_simple_background(d->fch, &d->ia->args, 0);
}
void gives_none(struct fuse_chan *fch) {
  struct fuse_fill_read_data data = {};
  struct iomap_read_ops ops = {};
  ops.submit_read = sends_twice;
  struct iomap_read_folio_ctx ctx = { .ops = &ops, .read_ctx = &data };
  iomap_readahead(&ctx);
}
void gives_two(struct fuse_chan *fch) {
  struct fuse_fill_read_data data = {};
  data.fch = fch;
  data.ia = fuse_io_alloc();
  data.ia2 = fuse_io_alloc();
  struct two_ops two = {};
  two.b.submit_read = sends_twice;
  struct iomap_read_folio_ctx ctx = { .ops = &two.b, .read_ctx = &data };
  iomap_readahead(&ctx);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        // The same of a table of functions.
        {.code = R"(struct two_ctx { struct iomap_read_folio_ctx a, b; };
static void sends_it_twice(struct iomap_read_folio_ctx *ctx) {
  struct fuse_fill_read_data *d = ctx->read_ctx;
  if (!d->ia || !d->ia2) return;
  d->ia->args.end = fuse_read_end;
  fuse_simple_background(d->fch, &d->ia->args, 0);
  fuse_simple_background(d->fch, &d->ia->args, 0);
}
static const struct iomap_read_ops twice_ops = {
  .submit_read = sends_it_twice,
};
void has_none(struct fuse_chan *fch) {
  struct fuse_fill_read_data data = {};
  struct iomap_read_folio_ctx ctx = { .ops = &twice_ops, .read_ctx = &data };
  iomap_readahead(&ctx);
}
void has_two(struct fuse_chan *fch) {
  struct fuse_fill_read_data data = {};
  data.fch = fch;
  data.ia = fuse_io_alloc();
  data.ia2 = fuse_io_alloc();
  struct two_ctx two = {};
  two.b.ops = &twice_ops;
  two.b.read_ctx = &data;
  iomap_readahead(&two.b);
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        // A loop puts a new one in one of two fields each time.
        {.code = R"(struct two_io { struct { struct fuse_io_args *ia; } a, b; };
void fills_one(void) {
  struct two_io *two = kzalloc_noprof(sizeof(*two), 0);
  if (!two) return;
  while (ask()) two->b.ia = fuse_io_alloc();
})",
         .where = "fs/fuse/file.c:fills_one",
         .reason = "puts too many in one of two"},
        // A cleanup function that is also called, of nothing.
        {.code = R"(static struct fuse_chan *cleanup_chan;
static void sends_what_is_held(int *held) {
  if (!held) return;
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.end = fuse_read_end;
  fuse_simple_background(cleanup_chan, &ia->args, 0);
  fuse_simple_background(cleanup_chan, &ia->args, 0);
}
void holds_none(void) { sends_what_is_held((void *)0); }
void holds_one(void) {
  int held __attribute__((cleanup(sends_what_is_held))) = 1;
})",
         .where = "fs/fuse/dev.c:fuse_args_to_req",
         .reason = "may send more than once"},
        // Who drops the last reference has the struct alone, but not the
        // arguments in it, which others may have sent.
        {.code = R"(struct held { struct fuse_args args; refcount_t count; };
void put_held(struct held *held) {
  if (refcount_dec_and_test(&held->count)) kfree(held);
})",
         .where = "fs/fuse/file.c:put_held",
         .reason = "frees arguments that may be sent"},
    }));

// kzalloc is an allocator of zeroed memory where its body says so.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Kzalloc, AddedCodeTest,
    ::testing::ValuesIn(std::vector<AddedCode>{
        {.code = R"(
# 1 "include/linux/slab.h"
static inline void *_kzalloc_noprof(size_t size, gfp_t flags) {
  return kmalloc_noprof(size, flags | 1U << ___GFP_ZERO_BIT);
}
# 1 "fs/fuse/file.c"
void sends(struct fuse_chan *fch) {
  struct fuse_io_args *ia = _kzalloc_noprof(sizeof(*ia), 0);
  if (ia) fuse_simple_request(fch, &ia->args);
})"},
        {.code = R"(
# 1 "include/linux/slab.h"
static inline void *_kzalloc_noprof(size_t size, gfp_t flags) {
  return kmalloc_noprof(size, flags);
}
# 1 "fs/fuse/file.c"
void sends(struct fuse_chan *fch) {
  struct fuse_io_args *ia = _kzalloc_noprof(sizeof(*ia), 0);
  if (ia) fuse_simple_request(fch, &ia->args);
})",
         .where = "fs/fuse/file.c:sends",
         .reason = "may pass armed or unknown end to"},
        {.code = R"(
# 1 "include/linux/slab.h"
static inline void *_kzalloc_noprof(size_t size, gfp_t flags) {
  return give(size);
}
# 1 "fs/fuse/file.c"
void sends(struct fuse_chan *fch) {
  struct fuse_io_args *ia = _kzalloc_noprof(sizeof(*ia), 0);
  if (ia) fuse_simple_request(fch, &ia->args);
})",
         .where = "fs/fuse/file.c:sends",
         .reason = "unverified void * cast to tracked type"},
        {.code = R"(
# 1 "include/linux/slab.h"
static inline void *_kzalloc_noprof(size_t size, gfp_t flags) {
  return (void *)0;
}
# 1 "fs/fuse/file.c"
void sends(struct fuse_chan *fch) {
  struct fuse_io_args *ia = _kzalloc_noprof(sizeof(*ia), 0);
  if (ia) fuse_simple_request(fch, &ia->args);
})",
         .where = "fs/fuse/file.c:sends",
         .reason = "unverified void * cast to tracked type"},
        {.code = R"(
# 1 "include/linux/slab.h"
static inline void *_kzalloc_noprof(size_t size, gfp_t flags) {
  ask(); return kmalloc_noprof(size, 1U << ___GFP_ZERO_BIT);
}
# 1 "fs/fuse/file.c"
void sends(struct fuse_chan *fch) {
  struct fuse_io_args *ia = _kzalloc_noprof(sizeof(*ia), 0);
  if (ia) fuse_simple_request(fch, &ia->args);
})",
         .where = "fs/fuse/file.c:sends",
         .reason = "unverified void * cast to tracked type"},
        {.code = R"(
# 1 "include/linux/slab.h"
static inline void *_kzalloc_noprof(size_t size, gfp_t flags) {
  for (;;) {}
}
# 1 "fs/fuse/file.c"
void sends(struct fuse_chan *fch) {
  struct fuse_io_args *ia = _kzalloc_noprof(sizeof(*ia), 0);
  if (ia) fuse_simple_request(fch, &ia->args);
})",
         .where = "fs/fuse/file.c:sends",
         .reason = "unverified void * cast to tracked type"},
    }));

// A path may not take a flag of the arguments of a file for 0.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    FlagThatAnotherMayHaveSet, WrongCaseTest,
    ::testing::ValuesIn(std::vector<WrongCase>{
           // Another member of the union is over it.
           {.was = "struct { unsigned fh; } open_outarg;",
            .is = "struct { unsigned long fh; } open_outarg;",
            .where = "fs/fuse/file.c:put_sync",
            .reason = "frees arguments that a request points to",
            .added = kPutsSync},
           // It is set when they are kept.
           {.was = "  if (!ff->args) { kfree(ff); return (void *)0; }",
            .is = "  if (!ff->args) { kfree(ff); return (void *)0; }\n"
            "  ff->args->release_args.args.abort_on_kill = 1;",
            .where = "fs/fuse/file.c:put_sync",
            .reason = "frees arguments that a request points to",
            .added = kPutsSync},
           // It is written as something else.
           {.was = "struct folio { int idx; };",
            .is = "struct folio { int idx; };\n"
            "static void over(void *args) { unsigned *at = args; at[1] = 1; }\n"
            "void gives(struct fuse_file *ff) {\n"
            "  over(&ff->args->release_args.args);\n"
            "}",
            .where = "fs/fuse/file.c:put_sync",
            .reason = "frees arguments that a request points to",
            .added = kPutsSync},
           {.was = "struct folio { int idx; };",
            .is = "struct folio { int idx; };\n"
            "void over(struct fuse_file *ff) {\n"
            "  void *args = &ff->args->release_args.args;\n"
            "  unsigned *at = args;\n"
            "  at[1] = 1;\n"
            "}",
            .where = "fs/fuse/file.c:put_sync",
            .reason = "frees arguments that a request points to",
            .added = kPutsSync},
       }));

// As in Linux 7.1.3, where a fatal signal ends the wait.
constexpr std::string_view kSendInit = R"(
# 1 "fs/fuse/inode.c"
static void process_init_reply(struct fuse_args *args) {
  struct fuse_io_args *ia = container_of(args, struct fuse_io_args, args);
  kfree(ia);
}
void fuse_send_init(struct fuse_chan *fch) {
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->args.abort_on_kill = 1;
  struct fuse_req *req = fuse_get_req(fch, 0);
  if (IS_ERR(req)) return;
  fuse_args_to_req(req, &ia->args);
  refcount_inc(&req->count);
  fuse_send_one(&fch->iq, req);
  if (!req->args->abort_on_kill)
    while (!test_bit(FR_FINISHED, &req->flags)) ask();
  fuse_put_request(req);
  process_init_reply(&ia->args);
}
)";

struct SentInit {
  std::string_view kernel;
  std::string_view reason = {};  // of what is refused; empty where nothing is
  std::string_view was = {};
  std::string_view is = {};
  std::string_view where = "process_init_reply";
};

void PrintTo(const SentInit &c, std::ostream *absl_nonnull out) {
  *out << c.kernel << " " << c.is;
}

class SentInitTest : public ::testing::TestWithParam<SentInit> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(SentInitTest, IsExcusedWhereTheBugIs) {
  const SentInit &c = GetParam();
  std::string code = absl::StrCat(kDev, kSendInit);
  if (!c.was.empty()) {
    ASSERT_THAT(code, HasSubstr(c.was));
    code = absl::StrReplaceAll(code, {{c.was, c.is}});
  }
  std::vector<std::string> prior = {
      "k counted fs/fuse/file.c:fuse_file_put | count=fuse_file.count "
      "| held in=-"};
  std::vector<std::string> refused = RefusedIn(RowsOf(code, prior, c.kernel));
  if (c.reason.empty()) {
    EXPECT_THAT(refused, IsEmpty());
  } else {
    std::string there = absl::StrCat("fs/fuse/inode.c:", c.where,
                                     " not derived: request `end`: ");
    EXPECT_THAT(refused, Each(HasSubstr(there)));
    EXPECT_THAT(refused, Contains(HasSubstr(absl::StrCat(there, c.reason))));
  }
}

constexpr std::string_view kFreesArguments =
    "frees arguments that a request points to";
constexpr std::string_view kNotThere = "is excused for a use after free";

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Releases, SentInitTest,
    ::testing::ValuesIn(std::vector<SentInit>{
        {.kernel = "6.18.24", .reason = kFreesArguments},
        {.kernel = "6.18.25"},
        {.kernel = "6.19.14", .reason = kFreesArguments},
        {.kernel = "7.1.3"},
        {.kernel = "7.2.2"},
        {.kernel = "7.2.3", .reason = kFreesArguments},
        {.kernel = "7.4", .was = "abort_on_kill = 1", .is = "noreply = 1"},
        // It is mended, or others free as it does.
        {.kernel = "7.1.3",
         .reason = kNotThere,
         .was = "abort_on_kill = 1",
         .is = "noreply = 1"},
        // Another way to the same kfree, which is not the bug.
        {.kernel = "7.1.3",
         .reason = "frees arguments with an end that a request points to",
         .was = "  ia->args.abort_on_kill = 1;\n",
         .is = "  if (ask()) {\n"
               "    struct fuse_req *other = fuse_get_req(fch, 0);\n"
               "    if (IS_ERR(other)) return;\n"
               "    ia->args.end = fuse_read_end;\n"
               "    other->args = &ia->args;\n"
               "    process_init_reply(&ia->args);\n"
               "    return;\n"
               "  }\n"
               "  ia->args.abort_on_kill = 1;\n"},
        {.kernel = "7.1.3",
         .reason = kNotThere,
         .was = "void fuse_send_init(",
         .is = "void (*frees(void))(struct fuse_args *) {\n"
               "  return process_init_reply;\n"
               "}\n"
               "void fuse_send_init("},
        // What else is refused in a release of the bug.
        {.kernel = "7.1.3",
         .reason = "calls end without",
         .was = "static void process_init_reply(struct",
         .is = "void ends(struct fuse_args *args) { args->end(args, 0); }\n"
               "static void process_init_reply(struct",
         .where = "ends"},
        {.kernel = "7.1.3",
         .reason = "calls end without",
         .was = "  kfree(ia);\n}\nvoid fuse_send_init(",
         .is = "  args->end(args, 0);\n  kfree(ia);\n}\n"
               "void fuse_send_init("},
        {.kernel = "7.1.3",
         .reason = kFreesArguments,
         .was = "fuse_send_init",
         .is = "fuse_other_init"},
        {.kernel = "7.1.3",
         .reason = kNotThere,
         .was = "void fuse_send_init(",
         .is = "void (*const frees)(struct fuse_args *) ="
               " process_init_reply;\n"
               "void fuse_send_init("},
    }));

constexpr std::string_view kDirectIo = R"(
# 1 "include/linux/spinlock.h"
static inline int *spinlock_check(struct spinlock *lock) { return &lock->raw; }
void lock_it(struct spinlock *lock);
void other_lock(int *lock);
# 1 "fs/fuse/file.c"
static void own_lock(struct spinlock *lock) { lock->raw = 1; }
static unsigned long frag_size(struct iov_iter *ii, unsigned long max_size) {
  return ({
    unsigned long ux = iov_iter_single_seg_count(ii);
    unsigned long uy = max_size;
    ux < uy ? ux : uy;
  });
}
static int get_pages(struct fuse_io_args *ia, struct iov_iter *ii,
                     unsigned long *nbytesp, unsigned max_pages) {
  unsigned long nbytes = 0;
  long ret = 0;
  struct page **pages = (void *)0;
  if (ask()) {
    *nbytesp = frag_size(ii, *nbytesp);
    return 0;
  }
  while (nbytes < *nbytesp && ask()) {
    unsigned long start;
    ret = iov_iter_extract_pages(ii, &pages, *nbytesp - nbytes, max_pages, 0,
                                 &start);
    if (ret < 0) break;
    if (!ret) break;
    nbytes += ret;
    if (nbytes && ask()) break;
    while (ask()) ret -= 1;
  }
  *nbytesp = nbytes;
  return ret < 0 ? ret : 0;
}
static long send_async(struct fuse_chan *fch, struct fuse_io_args *ia,
                       unsigned long num) {
  int err;
  ia->args.end = fuse_read_end;
  err = fuse_simple_background(fch, &ia->args, 0);
  if (err) fuse_read_end(&ia->args, err);
  return num;
}
static long send_io(struct fuse_chan *fch, struct fuse_io_args *ia,
                    unsigned long num) {
  if (ia->io->async) return send_async(fch, ia, num);
  return fuse_simple_request(fch, &ia->args);
}
void direct_io(struct fuse_chan *fch, struct fuse_io_priv *io,
               struct iov_iter *ii, unsigned long count, unsigned max) {
  unsigned long nmax = max;
  struct fuse_io_args *ia = fuse_io_alloc();
  if (!ia) return;
  ia->io = io;
  unsigned long nbytes = ({
    unsigned long ux = count;
    unsigned long uy = nmax;
    ux < uy ? ux : uy;
  });
  int err = get_pages(ia, ii, &nbytes, 4);
  if (err && !nbytes) {
    kfree(ia);
    return;
  }
  long nres = send_io(fch, ia, nbytes);
  if (!io->async || nres < 0) kfree(ia);
}
static void io_release(struct kref *kref) {
  kfree(container_of(kref, struct fuse_io_priv, refs));
}
static void io_worker(struct work_struct *work) {
  struct fuse_io_priv *io = container_of(work, struct fuse_io_priv, work);
  kref_put(&io->refs, io_release);
}
static void io_other(struct kref *kref) { kref[1].refcount.refs = 0; }
static void io_past(struct kref *kref) {
  struct work_struct *work = (struct work_struct *)kref;
  kfree(container_of(work, struct fuse_io_priv, work));
}
void direct_IO(struct fuse_chan *fch, struct iov_iter *ii) {
  struct fuse_io_priv *io = kzalloc_noprof(sizeof(*io), 0);
  if (!io) return;
  spinlock_check(&io->lock);
  lock_it(&io->lock);
  (void)&io->lock;
  (&io->lock)->raw = 0;
  *(&io->lock) = (struct spinlock){ 0 };
  io->async = ask();
  direct_io(fch, io, ii, ask_size(), ask());
  (&io->work)->func = io_worker;
  queue_work((void *)0, &io->work);
  kref_put(&io->refs, io_release);
  struct fuse_io_priv sync = { .async = 0 };
  direct_io(fch, &sync, ii, ask_size(), ask());
}
void fuse_retrieve(struct fuse_chan *fch) {)";

// Where a size is as wide as max_read, which may say any number.
TEST(EndOnceTest, FollowsASizeOf32Bits) {
  std::string code =
      With({{"void fuse_retrieve(struct fuse_chan *fch) {", kDirectIo}});
  std::vector<std::string> prior = {
      "k counted fs/fuse/file.c:fuse_file_put | count=fuse_file.count "
      "| held in=-"};
  EXPECT_THAT(RefusedIn(RowsOf(code, prior, "k",
                               {"-std=gnu11", "--target=mips-linux-gnu"})),
              IsEmpty());
}

struct DirectIo {
  std::string_view name = {};
  std::string_view was = {};
  std::string_view is = {};
  std::string_view reason = "frees object after async send";
};

void PrintTo(const DirectIo &c, std::ostream *absl_nonnull out) {
  *out << c.name << c.is;
}

class DirectIoTest : public ::testing::TestWithParam<DirectIo> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(DirectIoTest, IsRefusedWhereItMayFreeWhatIsSent) {
  const DirectIo &c = GetParam();
  std::string code(kDirectIo);
  if (!c.was.empty()) {
    ASSERT_THAT(code, HasSubstr(c.was));
    code = absl::StrReplaceAll(code, {{c.was, c.is}});
  }
  std::vector<std::string> refused = RefusedIn(RowsWithCounted(
      With({{"void fuse_retrieve(struct fuse_chan *fch) {", code}})));
  if (c.was.empty() || c.is.ends_with("/*fine*/")) {
    EXPECT_THAT(refused, IsEmpty());
  } else {
    EXPECT_THAT(refused, Contains(HasSubstr(c.reason)));
  }
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Numbers, DirectIoTest,
    ::testing::ValuesIn(std::vector<DirectIo>{
        {.name = "AsTheKernel"},
        // Nothing says that what this returns is not in use.
        {.name = "OfAnotherAllocator",
         .was = "kzalloc_noprof(sizeof(*io), 0)",
         .is = "give(sizeof(*io))"},
        {.name = "OfOneWithMemoryInIt",
         .was = "kzalloc_noprof(sizeof(*io), 0)",
         .is = "kmalloc_noprof(sizeof(*io), 0) /*fine*/"},
        {.name = "AnyNumberIsAskedFor",
         .was = "unsigned long nmax = max;",
         .is = "unsigned long nmax = ask_size(); /*fine*/"},
        {.name = "APieceOfAnyLength",
         .was = "ux = iov_iter_single_seg_count(ii);",
         .is = "ux = ask_size();"},
        {.name = "TheGreaterOne",
         .was = "uy = max_size;\n    ux < uy ? ux : uy;",
         .is = "uy = ask_size();\n    ux < uy ? uy : ux;"},
        {.name = "AnErrorIsAdded", .was = "if (ret < 0) break;", .is = ""},
        {.name = "AddsItTwice",
         .was = "nbytes += ret;",
         .is = "nbytes += ret; nbytes += ret;"},
        {.name = "AddsACopyOfIt",
         .was = "nbytes += ret;",
         .is = "long same = ret; nbytes += ret; nbytes += same;"},
        {.name = "PutsItBack",
         .was = "nbytes += ret;",
         .is = "nbytes += ret; iov_iter_revert(ii, ret);"},
        {.name = "AnotherPutsItBack",
         .was = "nbytes += ret;",
         .is = "nbytes += ret; (void)frag_size(ii, 1);"},
        {.name = "OfAnotherIterator",
         .was = "nbytes += ret;",
         .is = "nbytes += ret; ii = ask_iterator();"},
        {.name = "OfTwoIterators",
         .was = "ret = iov_iter_extract_pages(ii,",
         .is = "struct iov_iter *other = ask_iterator();\n"
               "    ret = iov_iter_extract_pages(ask() ? ii : other,"},
        {.name = "AnotherHasItsAddress",
         .was = "    unsigned long start;",
         .is = "    unsigned long start; look(&ii);"},
        {.name = "AddsAnother",
         .was = "nbytes += ret;",
         .is = "nbytes += ask_size();"},
        {.name = "TakesItAway",
         .was = "nbytes += ret;",
         .is = "nbytes -= ret;"},
        {.name = "AnotherMayChangeIt",
         .was = "  *nbytesp = nbytes;",
         .is = "  *nbytesp = nbytes; look(nbytesp);"},
        {.name = "AnotherMayChangeItLater",
         .was = "  unsigned long nbytes = 0;",
         .is = "  unsigned long nbytes = 0; look(nbytesp);"},
        {.name = "ChangesAPartOfIt",
         .was = "  *nbytesp = nbytes;",
         .is = "  *nbytesp = nbytes; *(int *)nbytesp = -1;"},
        {.name = "AnInt", .was = "  return num;", .is = "  return (int)num;"},
        {.name = "TheNegative", .was = "  return num;", .is = "  return -num;"},
        {.name = "OneMore", .was = "  return num;", .is = "  return num + 1;"},
        {.name = "TheOtherWayRound",
         .was = "nres < 0) kfree",
         .is = "nres >= 0) kfree"},
        {.name = "NotGreater",
         .was = "nres < 0) kfree",
         .is = "nres <= 0) kfree"},
        {.name = "IsNotLess",
         .was = "if (!io->async || nres < 0) kfree",
         .is = "if (!io->async || !(nres >= 0)) kfree /*fine*/"},
        // Who has an address in it has all of it.
        {.name = "OthersHaveTheLock",
         .was = "  spinlock_check(&io->lock);",
         .is = "  *spinlock_check(&io->lock) = 0;"},
        {.name = "AnotherSetsTheFlag",
         .was = "static long send_async(",
         .is = "void flips(struct fuse_io_priv *io) { io->async = 0; }\n"
               "static long send_async("},
        {.name = "AnotherHasTheAddressOfTheFlag",
         .was = "static long send_async(",
         .is = "void gives(struct fuse_io_priv *io) { look(&io->async); }\n"
               "static long send_async("},
        {.name = "AnotherHasTheBytes",
         .was = "static long send_async(",
         .is = "void gives(struct fuse_io_priv *io) { look(io); }\n"
               "static long send_async("},
        {.name = "AnotherCopiesOver",
         .was = "static long send_async(",
         .is = "void copies(struct fuse_io_priv *io) {\n"
               "  struct fuse_io_priv none = { .async = 0 };\n"
               "  *io = none;\n"
               "}\n"
               "static long send_async("},
        {.name = "AnotherAsksWhetherItIsThere",
         .was = "static long send_async(",
         .is = "void asks(struct fuse_io_priv *io) { if ((_Bool)io) ask(); (void)io; }\n"
               "static long send_async(/*fine*/"},
        {.name = "AnotherAsksInParentheses",
         .was = "static long send_async(",
         .is = "void asks(struct fuse_io_priv *io) { if ((io->async)) ask(); }\n"
               "static long send_async(/*fine*/"},
        {.name = "AnotherFreesIt",
         .was = "static long send_async(",
         .is = "void frees(struct fuse_io_priv *io) { kfree(io); }\n"
               "static long send_async(/*fine*/"},
        {.name = "AnotherHasItsNumber",
         .was = "static long send_async(",
         .is = "void gives(struct fuse_io_priv *io) { look((void *)(unsigned long)io); }\n"
               "static long send_async("},
        {.name = "AnotherWritesItsBytes",
         .was = "static long send_async(",
         .is = "void writes(struct fuse_io_priv *io, void *p) { memcpy(io, p, 4); }\n"
               "static long send_async("},
        {.name = "AnotherAddsToTheFlag",
         .was = "static long send_async(",
         .is = "void adds(struct fuse_io_priv *io) { io->async |= 1; }\n"
               "static long send_async("},
        {.name = "AnotherCopiesIt",
         .was = "static long send_async(",
         .is = "void copies(struct fuse_io_priv *io) { struct fuse_io_priv one = *io; look(&one); }\n"
               "static long send_async("},
        {.name = "AFixedOneHasTheFlagSet",
         .was = "static long send_async(",
         .is = "static struct fuse_io_priv fixed; void sets(void) { fixed.async = 1; }\n"
               "static long send_async("},
        {.name = "AnotherCountsIt",
         .was = "static long send_async(",
         .is = "void counts(struct fuse_io_priv *io) { io->async++; }\n"
               "static long send_async("},
        {.name = "AnotherTakesItForANumber",
         .was = "static long send_async(",
         .is = "void writes(struct fuse_io_priv *io) { *(int *)io = 0; }\n"
               "static long send_async("},
    }),
    [](const ::testing::TestParamInfo<DirectIo> &one) {
      return std::string(one.param.name);
    });

constexpr std::string_view kGives = "  lock_it(&io->lock);\n";

// Who is given a part of a fuse_io_priv is known to change that alone.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    PartThatIsGivenAway, DirectIoTest,
    ::testing::ValuesIn(std::vector<DirectIo>{
        {.was = kGives, .is = "  lock_it((struct spinlock *)&io->lock.raw); /*fine*/"},
        {.was = kGives,
         .is = "  other_lock(&io->lock.raw);\n",
         .reason = "gives a part of a fuse_io_priv to " "other_lock of include/linux/spinlock.h as void (int *)"},
        {.was = kGives,
         .is = "  other_lock(&(&io->lock)->raw);\n",
         .reason = "gives a part of a fuse_io_priv to " "other_lock of include/linux/spinlock.h as void (int *)"},
        {.was = kGives,
         .is = "  other_lock(spinlock_check(&io->lock));\n",
         .reason = "gives a part of a fuse_io_priv to " "other_lock of include/linux/spinlock.h as void (int *)"},
        {.was = kGives,
         .is = "  int *raw = &io->lock.raw; ask();\n",
         .reason = "gives a part of a fuse_io_priv to " "what is not followed"},
        {.was = kGives,
         .is = "  own_lock(&io->lock);\n",
         .reason = "gives a part of a fuse_io_priv to " "what is not followed"},
        {.was = kGives,
         .is = "  if (!&io->lock) return;\n",
         .reason = "gives a part of a fuse_io_priv to " "what is not followed"},
        {.was = kGives, .is = "  kfree(&io->lock); /*fine*/"},
        {.was = kGives,
         .is = "  memcpy(&io->lock, fch, 4);\n",
         .reason = "gives a part of a fuse_io_priv to " "memcpy of"},
        {.was = kGives, .is = "  struct spinlock other; lock_it(&other); lock_it(&io->lock); /*fine*/"},
        {.was = kGives,
         .is = "  kref_put(&io->refs, io_other);\n",
         .reason = "gives a part of a fuse_io_priv to " "kref_put of include/linux/kref.h as int (struct kref *, void "
            "(*)(struct kref *)) (kref_put gives an address to a function that "
            "has no name)"},
        {.was = kGives,
         .is = "  kref_put(&io->refs, io_past);\n",
         .reason = "gives a part of a fuse_io_priv to " "kref_put of"},
        {.was = kGives,
         .is = "  kref_put(&io->refs, io->release);\n",
         .reason = "gives a part of a fuse_io_priv to " "kref_put of"},
        {.was = kGives,
         .is = "  kref_put(same_ref(&io->refs), io_release);\n",
         .reason = "gives a part of a fuse_io_priv to " "kref_put of"},
        {.was = kGives,
         .is = "  struct kref one = {};\n"
            "  put_one(&one, &io->refs, io_release);\n",
         .reason = "gives a part of a fuse_io_priv to " "put_one of"},
        {.was = kGives,
         .is = "  put_both(&io->refs, &io->refs, io_release);\n",
         .reason = "gives a part of a fuse_io_priv to " "put_both of"},
        {.was = kGives,
         .is = "  put_other(&io->refs, io_release, io_other);\n",
         .reason = "gives a part of a fuse_io_priv to " "put_other of"},
        {.was = kGives,
         .is = "  io->work.func = (void (*)(struct work_struct *))io_other;\n",
         .reason = "gives a part of a fuse_io_priv to " "what is not followed"},
        {.was = kGives,
         .is = "  void (*named)(struct spinlock *) = lock_it;\n"
            "  named(&io->lock);\n",
         .reason = "gives a part of a fuse_io_priv to " "what is not followed"},
    }));

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Review201AndRefuseByDefault, WrongCaseTest,
    ::testing::ValuesIn(std::vector<WrongCase>{
      // 1. Owner reached through wrapper holding fuse_args *, armed by static
      //    helper before synchronous send.
      // arm_via_wrapper_struct
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "struct args_box { struct fuse_args *p; };\n"
             "static void arm_box(struct args_box *b) {\n"
             "  b->p->end = fuse_read_end;\n"
             "}\n"
             "void send_armed_box(struct fuse_chan *fch) {\n"
             "  struct fuse_args a = {};\n"
             "  struct args_box b = { .p = &a };\n"
             "  arm_box(&b);\n"
             "  fuse_simple_request(fch, &a);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:send_armed_box",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // 2. Owner reached through fuse_fill_read_data in callback-table helper.
      // arm_data_helper_in_iomap_cb
      {.was = "static void fuse_iomap_read_folio_range("
              "struct iomap_read_folio_ctx *ctx) {\n"
              "  struct fuse_fill_read_data *data = ctx->read_ctx;\n"
              "  fuse_handle_readahead(data);\n"
              "}",
       .is = "static void arm_read_data(struct fuse_fill_read_data *d) {\n"
             "  if (d->ia) d->ia->args.end = fuse_read_end;\n"
             "}\n"
             "static void fuse_iomap_read_folio_range("
             "struct iomap_read_folio_ctx *ctx) {\n"
             "  struct fuse_fill_read_data *data = ctx->read_ctx;\n"
             "  fuse_handle_readahead(data);\n"
             "  arm_read_data(data);\n"
             "}",
       .where = "fs/fuse/file.c:fuse_send_readpages",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // 3. Reader leaking ff->args through a wrapper struct to static helper.
      // reader_leak_ff_via_wrapper_struct
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "struct args_box { struct fuse_args *p; };\n"
             "static void leak_box(struct args_box *b) { look(b->p); }\n"
             "void leak_ff_box(struct fuse_file *ff) {\n"
             "  struct args_box b = { .p = &ff->args->release_args.args };\n"
             "  leak_box(&b);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:leak_box",
       .reason = "gives an object, or an address in one, to look"},

      // 4. Owner reached through an intrusive list without refcount gate.
      // owner_via_list_head
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "struct ff_node { struct list_head lh; struct fuse_file *ff; };\n"
             "void arm_from_list(struct list_head *head) {\n"
             "  struct ff_node *n = container_of(head->next, struct ff_node, "
             "lh);\n"
             "  n->ff->args->release_args.args.end = fuse_read_end;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:arm_from_list",
       .reason = "sets end of arguments that others may have"},

      // 5. Alloc helper that caches a global alias before returning to ff->args.
      // realloc_helper_saves_alias
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "static union fuse_file_args *g_cached_fa;\n"
             "static union fuse_file_args *alloc_and_cache(void) {\n"
             "  union fuse_file_args *p = kzalloc_noprof(sizeof(*p), 0);\n"
             "  g_cached_fa = p;\n"
             "  return p;\n"
             "}\n"
             "void write_cached_fa(struct fuse_file *ff) {\n"
             "  ff->args = alloc_and_cache();\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:write_cached_fa",
       .reason = "keeps arguments that others may have in fuse_file.args"},

      // 6. Two different fields sharing one fresh allocation.
      // two_fields_share_one_alloc
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "struct other_owner { union fuse_file_args *fa; };\n"
             "void share_two_fields(struct fuse_file *ff,\n"
             "                      struct other_owner *o) {\n"
             "  union fuse_file_args *p = kzalloc_noprof(sizeof(*p), 0);\n"
             "  if (!p) return;\n"
             "  ff->args = p;\n"
             "  o->fa = p;\n"
             "}\n"
             "void arm_other_field(struct other_owner *o) {\n"
             "  o->fa->release_args.args.end = fuse_read_end;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:arm_other_field",
       .reason = "sets end on object after async send"},

      // 7. Arm two fuse_files, free only the first.
      // arm_two_owners_free_one
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void arm_two_free_one(struct fuse_file *ff1,\n"
             "                      struct fuse_file *ff2) {\n"
             "  if (refcount_dec_and_test(&ff1->count) &&\n"
             "      refcount_dec_and_test(&ff2->count)) {\n"
             "    ff1->args->release_args.args.end = fuse_release_end;\n"
             "    ff2->args->release_args.args.end = fuse_release_end;\n"
             "    kfree(ff1);\n"
             "  }\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:arm_two_free_one",
       .reason = "sets end on object after async send"},

      // 8. Arm two fuse_files, clear only ff1->args = NULL.
      // arm_two_owners_null_one
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void arm_two_null_one(struct fuse_file *ff1,\n"
             "                      struct fuse_file *ff2) {\n"
             "  if (refcount_dec_and_test(&ff1->count) &&\n"
             "      refcount_dec_and_test(&ff2->count)) {\n"
             "    ff1->args->release_args.args.end = fuse_release_end;\n"
             "    ff2->args->release_args.args.end = fuse_release_end;\n"
             "    ff1->args = (void *)0;\n"
             "  }\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:arm_two_null_one",
       .reason = "sets end on object after async send"},

      // 9. kfree(ff + 1) must not count as freeing ff.
      // kfree_wrong_offset_drops_taint
      {.was = "    kfree(ff);\n  }\n}",
       .is = "    kfree(ff + 1);\n  }\n}",
       .where = "fs/fuse/file.c:fuse_file_put",
       .reason = "disallowed binary operator on tracked object"},

      // 10. Setter in a static const callback table passed to unfollowed ext.
      // setter_in_local_const_table_passed_to_ext
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "struct arm_ops { void (*arm)(struct fuse_args *a); };\n"
             "static void cb_arm(struct fuse_args *a) {\n"
             "  a->end = fuse_read_end;\n"
             "}\n"
             "static const struct arm_ops g_arm_ops = { .arm = cb_arm };\n"
             "void ext_register_arm(const struct arm_ops *ops);\n"
             "void register_arm(void) { ext_register_arm(&g_arm_ops); }\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:register_arm",
       .reason = "gives an object, or an address in one, to ext_register_arm"},

      // 11. Returning a local-only callback table from an exported function.
      // return_local_const_ops_table
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "const struct iomap_read_ops *export_read_ops(void) {\n"
             "  return &fuse_iomap_read_ops;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:fuse_send_readpages",
       .reason = "sets end on object after async send"},


      // 13. Non-const static ops table filled at runtime.
      // runtime_filled_static_ops_table
      {.was = "static const struct iomap_read_ops fuse_iomap_read_ops = {\n"
              "  .read_folio_range = fuse_iomap_read_folio_range,\n"
              "  .submit_read = fuse_iomap_read_submit,\n"
              "  .flags = 1,\n"
              "};",
       .is = "static struct iomap_read_ops fuse_iomap_read_ops;\n"
             "void init_ops(void) {\n"
             "  fuse_iomap_read_ops.read_folio_range = "
             "fuse_iomap_read_folio_range;\n"
             "  fuse_iomap_read_ops.submit_read = fuse_iomap_read_submit;\n"
             "}",
       .where = "fs/fuse/file.c:fuse_send_readpages",
       .reason = "sets end on object after async send"},

      // 14. Loop that arms on its second pass before synchronous send.
      // loop_arms_on_second_pass
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    int pass = 0;\n"
             "    while (ask()) {\n"
             "      if (pass) ia->args.end = fuse_read_end;\n"
             "      err = (int)fuse_simple_request(fch, &ia->args);\n"
             "      pass = 1;\n"
             "    }",
       .where = "fs/fuse/file.c:fuse_read",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // 15. Conditional zeroing via ternary GFP_ZERO in kmalloc.
      // conditional_gfp_zero_kmalloc
      {.was = "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);",
       .is = "  void *kmalloc_noprof(size_t n, unsigned gfp);\n"
             "  struct fuse_io_args *ia = kmalloc_noprof(\n"
             "      sizeof(*ia), ask() ? (1U << ___GFP_ZERO_BIT) : 0);",
       .where = "fs/fuse/file.c:fuse_direct_io",
       .reason = "frees arguments that may be sent"},


      // 17. Conditional memset on uninitialized fuse_args before sync send.
      // conditional_zero_memset
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    struct fuse_args u;\n"
             "    if (ask()) memset(&u, 0, sizeof(u));\n"
             "    err = (int)fuse_simple_request(fch, &u);",
       .where = "fs/fuse/file.c:fuse_read",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // 18. memset of too few bytes (leaving `end` armed).
      // memset_too_few_bytes_armed
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    struct fuse_args u = {};\n"
             "    u.end = fuse_read_end;\n"
             "    memset(&u, 0, 4);\n"
             "    err = (int)fuse_simple_request(fch, &u);",
       .where = "fs/fuse/dev.c:fuse_args_to_req",
       .reason = "may send more than once"},

      // 19. memset of 0 bytes on uninitialized struct fuse_args.
      // memset_zero_bytes_uninit
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    struct fuse_args u;\n"
             "    memset(&u, 0, 0);\n"
             "    err = (int)fuse_simple_request(fch, &u);",
       .where = "fs/fuse/dev.c:fuse_args_to_req",
       .reason = "may send more than once"},

      // 20. container_of back from args to its owner, arming then sync send.
      // container_of_back_to_owner
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    struct fuse_args *ap = &ia->args;\n"
             "    struct fuse_io_args *back = "
             "container_of(ap, struct fuse_io_args, args);\n"
             "    back->args.end = fuse_read_end;\n"
             "    err = (int)fuse_simple_request(fch, ap);",
       .where = "fs/fuse/file.c:fuse_read",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // 21. Negative-offset container_of-shaped StmtExpr overwriting end.
      // negative_offset_container_of_overwrite
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void poison_neg_container(struct fuse_file *ff) {\n"
             "  struct fuse_args *shifted = ({\n"
             "    void *__mptr = (void *)&ff->args->release_args.args;\n"
             "    (struct fuse_args *)(__mptr - (-8));\n"
             "  });\n"
             "  *(void **)&shifted->opcode = (void *)fuse_read_end;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:poison_neg_container",
       .reason = "disallowed cast of tracked type to void *"},

      // 22. Indirect call taking wrapper struct pointing to heap ia.
      // indirect_call_box_heap_ia
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    struct { struct fuse_args *p; } box = { .p = &ia->args };\n"
             "    void (*cb)(void *) = (void (*)(void *))fch->cache;\n"
             "    cb(&box);\n"
             "    err = (int)fuse_simple_request(fch, &ia->args);",
       .where = "fs/fuse/file.c:fuse_read",
       .reason = "args owner initialised with non-null args"},

      // 23. Direct external call passing &p (pointer to heap ia).
      // external_call_ptr_to_heap_ia
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    struct fuse_io_args *p = ia;\n"
             "    look(&p);\n"
             "    err = (int)fuse_simple_request(fch, &ia->args);",
       .where = "fs/fuse/file.c:fuse_read",
       .reason = "gives an object, or an address in one, to look"},

      // 24. Calling unsafe funnel __fuse_simple_request via function pointer.
      // indirect_call_to_unsafe_funnel
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void send_indirect_uninit(struct fuse_chan *fch) {\n"
             "  long (*fn)(struct fuse_chan *, struct fuse_args *) = "
             "__fuse_simple_request;\n"
             "  struct fuse_args uninit_a;\n"
             "  fn(fch, &uninit_a);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:send_indirect_uninit",
       .reason = "indirect call on tracked object"},

      // 25. WRITE_ONCE on args->end before synchronous send.
      // write_once_args_end
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    *(void (*volatile *)(struct fuse_args *, int))&ia->args.end "
             "= fuse_read_end;\n"
             "    err = (int)fuse_simple_request(fch, &ia->args);",
       .where = "fs/fuse/file.c:fuse_read",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // 26. WRITE_ONCE on ff->args aliasing one allocation across two owners.
      // write_once_ff_args_alias
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void write_once_alias(struct fuse_file *a, struct fuse_file *b) "
             "{\n"
             "  union fuse_file_args *p = kzalloc_noprof(sizeof(*p), 0);\n"
             "  *(union fuse_file_args *volatile *)&a->args = p;\n"
             "  *(union fuse_file_args *volatile *)&b->args = p;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:write_once_alias",
       .reason = "keeps arguments that others may have in fuse_file.args"},

      // 27. xchg/look on &ff->args (address of tracked owner field).
      // xchg_or_look_addr_of_ff_args
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void xchg_ff_args(struct fuse_file *ff) {\n"
             "  look(&ff->args);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:xchg_ff_args",
       .reason = "gives an object, or an address in one, to look"},

      // 28. Standard ternary choosing between clean and armed args.
      // ternary_clean_or_armed
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    struct fuse_args armed = {};\n"
             "    armed.end = fuse_read_end;\n"
             "    err = (int)fuse_simple_request(fch, ask() ? &ia->args : "
             "&armed);",
       .where = "fs/fuse/file.c:fuse_read",
       .reason = "disallowed ternary on tracked type"},

      // 29. Comma expression setting end before synchronous send.
      // comma_expr_arm_end
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    ia->args.end = (ask(), fuse_read_end);\n"
             "    err = (int)fuse_simple_request(fch, &ia->args);",
       .where = "fs/fuse/file.c:fuse_read",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // 30. GNU binary conditional `req ?: NULL` hiding escape on error.
      // binary_cond_hides_req_escape_on_error
      {.was = "  if (!fuse_request_queue_background(req)) {\n"
              "    fuse_put_request(req);\n"
              "    return -107;\n"
              "  }",
       .is = "  if (!fuse_request_queue_background(req ?: (void *)0)) {\n"
             "    fuse_put_request(req);\n"
             "    return -107;\n"
             "  }\n"
             "  return -107;",
       .where = "fs/fuse/dev.c:fuse_simple_background",
       .reason =
           "unsupported C form BinaryConditionalOperator on tracked object"},

      // 31. Compound literal hiding req escape on error return in bg funnel.
      // compound_literal_hides_req_escape
      {.was = "  if (!fuse_request_queue_background(req)) {\n"
              "    fuse_put_request(req);\n"
              "    return -107;\n"
              "  }",
       .is = "  look(&(struct { struct fuse_req *r; }){ .r = req });\n"
             "  if (ask()) return -5;\n"
             "  if (!fuse_request_queue_background(req)) {\n"
             "    fuse_put_request(req);\n"
             "    return -107;\n"
             "  }",
       .where = "fs/fuse/dev.c:fuse_simple_background",
       .reason = "gives an object, or an address in one, to look"},

      // 32. GNU binary conditional `ff->args ?: NULL` leaking ff->args.
      // binary_cond_hides_ff_args_leak
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void leak_ff_elvis(struct fuse_file *ff) {\n"
             "  look(ff->args ?: (void *)0);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:leak_ff_elvis",
       .reason = "gives an object, or an address in one, to look"},

      // 33. goto jumping into armed path (bypassing FR_FINISHED).
      // goto_bypass_fr_finished
      {.was = "  if (test_and_set_bit(FR_FINISHED, &req->flags))\n"
              "    goto put_request;",
       .is = "  if (ask()) goto do_end;\n"
             "  if (test_and_set_bit(FR_FINISHED, &req->flags))\n"
             "    goto put_request;\n"
             "do_end:",
       .where = "fs/fuse/dev.c:fuse_request_end",
       .reason = "calls end without atomic FR_FINISHED gate"},

      // 34. goto jumping from async armed path into sync fuse_simple_request.
      // goto_from_armed_to_sync
      {.was = "  if (async) {\n"
              "    ia->args.end = fuse_read_end;\n"
              "    err = fuse_simple_background(fch, &ia->args, 0);\n"
              "    if (!err) return;\n"
              "  } else {\n"
              "    err = (int)fuse_simple_request(fch, &ia->args);\n"
              "  }",
       .is = "  if (async) {\n"
             "    ia->args.end = fuse_read_end;\n"
             "    if (ask()) goto do_sync;\n"
             "    err = fuse_simple_background(fch, &ia->args, 0);\n"
             "    if (!err) return;\n"
             "  } else {\n"
             "do_sync:\n"
             "    err = (int)fuse_simple_request(fch, &ia->args);\n"
             "  }",
       .where = "fs/fuse/file.c:fuse_read",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // 35. Overlay struct cast poisoning ff->args.
      // overlay_struct_cast_poisons_ff_args
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "struct args_overlay {\n"
             "  unsigned pad;\n"
             "  void *fake_end;\n"
             "  struct fuse_args dummy;\n"
             "};\n"
             "void poison_overlay(struct fuse_file *ff) {\n"
             "  struct args_overlay *ov = (struct args_overlay *)"
             "&ff->args->release_args.args;\n"
             "  ov->fake_end = (void *)fuse_read_end;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:poison_overlay",
       .reason = "disallowed pointer cast on tracked type"},

      // 36. Overlay struct cast clearing req->flags.
      // overlay_struct_cast_clears_req_flags
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "struct req_overlay {\n"
             "  struct list_head l1;\n"
             "  struct list_head l2;\n"
             "  refcount_t c;\n"
             "  unsigned long fake_flags;\n"
             "  struct fuse_req dummy;\n"
             "};\n"
             "void clear_req_overlay(struct fuse_req *req) {\n"
             "  struct req_overlay *ro = (struct req_overlay *)req;\n"
             "  ro->fake_flags = 0;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:clear_req_overlay",
       .reason = "disallowed pointer cast on tracked type"},

      // 37. Laundering struct fuse_args * to void * via identity helper call.
      // launder_args_via_void_id_helper
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "static void *id_void(void *p) { return p; }\n"
             "void send_laundered(struct fuse_chan *fch) {\n"
             "  struct fuse_args a = {};\n"
             "  void *v = id_void(&a);\n"
             "  *(void **)((char *)v + 8) = (void *)fuse_read_end;\n"
             "  fuse_simple_request(fch, &a);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:send_laundered",
       .reason = "disallowed cast of tracked type to void *"},

      // 38. memcpy of struct fuse_file via void * locals.
      // memcpy_fuse_file_via_void_ptrs
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void memcpy_ff_void(struct fuse_file *dst,\n"
             "                    struct fuse_file *src) {\n"
             "  void *d = dst;\n"
             "  void *s = src;\n"
             "  memcpy(d, s, sizeof(*dst));\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:memcpy_ff_void",
       .reason = "disallowed cast of tracked type to void *"},

      // 39. Union over struct holding TWO fuse_args overlapping first.end.
      // union_two_fuse_args_overlaps_first_end
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "struct two_args { struct fuse_args first; "
             "struct fuse_args second; };\n"
             "union two_u { struct two_args t; void *raw[2]; };\n"
             "static void set_two_u_raw(union two_u *u) {\n"
             "  u->raw[1] = (void *)fuse_read_end;\n"
             "}\n"
             "void send_two_u(struct fuse_chan *fch) {\n"
             "  union two_u *u = kzalloc_noprof(sizeof(*u), 0);\n"
             "  if (!u) return;\n"
             "  set_two_u_raw(u);\n"
             "  fuse_simple_request(fch, &u->t.first);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:send_two_u",
       .reason = "union member access on tracked type"},

      // 40. Indexed store ff->args[i].release_args.args.end = fuse_read_end.
      // indexed_store_end_on_ff_args
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void poison_indexed_ff(struct fuse_file *ff) {\n"
             "  int i = ask() & 1;\n"
             "  ff->args[i].release_args.args.end = fuse_read_end;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:poison_indexed_ff",
       .reason = "sets end of arguments that others may have"},

      // 41. Loading ff->args twice, arming ra1 and sending ra2 synchronously.
      // double_load_ff_args_arm_one_send_other
      {.was = "    struct fuse_release_args *ra = &ff->args->release_args;\n"
              "    struct fuse_args *args = ra ? &ra->args : (void *)0;\n"
              "    if (!args) {\n"
              "    } else if (sync) {\n"
              "      fuse_simple_request(ff->fch, args);\n"
              "      fuse_release_end(args, 0);\n"
              "    } else {\n"
              "      args->end = fuse_release_end;\n"
              "      if (fuse_simple_background(ff->fch, args, 0))\n"
              "        fuse_release_end(args, -107);\n"
              "    }",
       .is = "    struct fuse_release_args *ra1 = &ff->args->release_args;\n"
             "    struct fuse_release_args *ra2 = &ff->args->release_args;\n"
             "    if (sync) {\n"
             "      ra1->args.end = fuse_release_end;\n"
             "      fuse_simple_request(ff->fch, &ra2->args);\n"
             "    }",
       .where = "fs/fuse/file.c:fuse_file_put",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // 42. Loading clean field ff.args from local populated by unfollowed ext.
      // external_populated_local_fuse_file_clean_load
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void send_ext_local_ff(struct fuse_chan *fch) {\n"
             "  struct fuse_file ff = {};\n"
             "  look(&ff);\n"
             "  fuse_simple_request(fch, &ff.args->release_args.args);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:send_ext_local_ff",
       .reason = "gives an object, or an address in one, to look"},

      // 43. External caller copies ctx by value and calls armed submit_read.
      // external_caller_struct_copy_loses_cb
      {.was = "static void fuse_iomap_read_submit("
              "struct iomap_read_folio_ctx *ctx) {\n"
              "  struct fuse_fill_read_data *data = ctx->read_ctx;\n"
              "  if (data->ia) fuse_send_readpages(data->ia, data->fch, "
              "ask());\n"
              "}",
       .is = "static void fuse_iomap_read_submit("
             "struct iomap_read_folio_ctx *ctx) {\n"
             "  struct fuse_fill_read_data *data = ctx->read_ctx;\n"
             "  if (data->ia) {\n"
             "    data->ia->args.end = fuse_read_end;\n"
             "    fuse_simple_request(data->fch, &data->ia->args);\n"
             "  }\n"
             "}",
       .where = "fs/fuse/file.c:fuse_iomap_read_submit",
       .reason = "sets end on object after async send",
       .caller_was = "  if (ctx->ops->submit_read) ctx->ops->submit_read(ctx);",
       .caller_is = "  struct iomap_read_folio_ctx copy = *ctx;\n"
                    "  if (copy.ops->submit_read) copy.ops->submit_read(&copy);"},

      // 44. Taking address of &args.opcode and char * pointer arithmetic.
      // field_ptr_arith_overwrites_end
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void overwrite_end_from_opcode(struct fuse_file *ff) {\n"
             "  char *p = (char *)&ff->args->release_args.args.opcode;\n"
             "  *(void **)(p + 8) = (void *)fuse_read_end;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:overwrite_end_from_opcode",
       .reason = "casts address of member fuse_args.opcode"},

      // 45. refcount_dec_and_test on one embedded fuse_file arms sibling.
      // refcount_counted_per_base_not_offset
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "struct ff_pair { struct fuse_file a; struct fuse_file b; };\n"
             "void arm_sibling_ff(struct ff_pair *p) {\n"
             "  if (refcount_dec_and_test(&p->a.count)) {\n"
             "    p->b.args->release_args.args.end = fuse_release_end;\n"
             "    kfree(&p->a);\n"
             "  }\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:arm_sibling_ff",
       .reason = "by-value embedded args owner ff_pair.a"},

      // 46. External caller uses local int pass counter calling armed submit.
      // external_caller_dropped_int_counter
      {.was = "static void fuse_iomap_read_submit("
              "struct iomap_read_folio_ctx *ctx) {\n"
              "  struct fuse_fill_read_data *data = ctx->read_ctx;\n"
              "  if (data->ia) fuse_send_readpages(data->ia, data->fch, "
              "ask());\n"
              "}",
       .is = "static void fuse_iomap_read_submit("
             "struct iomap_read_folio_ctx *ctx) {\n"
             "  struct fuse_fill_read_data *data = ctx->read_ctx;\n"
             "  if (data->ia) {\n"
             "    data->ia->args.end = fuse_read_end;\n"
             "    fuse_simple_request(data->fch, &data->ia->args);\n"
             "  }\n"
             "}",
       .where = "fs/fuse/file.c:fuse_iomap_read_submit",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request",
       .caller_was = "  if (ctx->ops->submit_read) ctx->ops->submit_read(ctx);",
       .caller_is = "  int armed_pass = 0;\n"
                    "  while (ask()) {\n"
                    "    if (armed_pass && ctx->ops->submit_read)\n"
                    "      ctx->ops->submit_read(ctx);\n"
                    "    armed_pass = 1;\n"
                    "  }"},

      // Point 1a: Two aliased parameters f(&x, &x), arms first, sends second.
      // point1_aliased_params_same_var
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "static void arm_and_send(struct fuse_chan *fch,\n"
             "                         struct fuse_args *p,\n"
             "                         struct fuse_args *q) {\n"
             "  p->end = fuse_read_end;\n"
             "  fuse_simple_request(fch, q);\n"
             "}\n"
             "void call_aliased(struct fuse_chan *fch) {\n"
             "  struct fuse_args a = {};\n"
             "  arm_and_send(fch, &a, &a);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:arm_and_send",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // Point 1b: Two aliased parameters g(ia, &ia->args).
      // point1_aliased_params_holder_and_sub
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "static void arm_holder_send_args(struct fuse_chan *fch,\n"
             "                                 struct fuse_io_args *h,\n"
             "                                 struct fuse_args *a) {\n"
             "  h->args.end = fuse_read_end;\n"
             "  fuse_simple_request(fch, a);\n"
             "}\n"
             "void call_aliased_sub(struct fuse_chan *fch) {\n"
             "  struct fuse_io_args ia = {};\n"
             "  arm_holder_send_args(fch, &ia, &ia.args);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:arm_holder_send_args",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // Point 1c: Two aliased parameters h(data, data->ia) (owner + child).
      // point1_aliased_params_owner_linked
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "static void arm_owner_send_child(struct fuse_chan *fch,\n"
             "                                 struct fuse_fill_read_data *d,\n"
             "                                 struct fuse_io_args *ia) {\n"
             "  if (d->ia) d->ia->args.end = fuse_read_end;\n"
             "  fuse_simple_request(fch, &ia->args);\n"
             "}\n"
             "void call_owner_child(struct fuse_chan *fch) {\n"
             "  struct fuse_fill_read_data d = {};\n"
             "  d.ia = fuse_io_alloc();\n"
             "  if (d.ia) arm_owner_send_child(fch, &d, d.ia);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:arm_owner_send_child",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // Point 2a: Double load from opaque slot ctx->read_ctx.
      // point2_double_load_read_ctx
      {.was = "static void fuse_iomap_read_submit("
              "struct iomap_read_folio_ctx *ctx) {\n"
              "  struct fuse_fill_read_data *data = ctx->read_ctx;\n"
              "  if (data->ia) fuse_send_readpages(data->ia, data->fch, "
              "ask());\n"
              "}",
       .is = "static void fuse_iomap_read_submit("
             "struct iomap_read_folio_ctx *ctx) {\n"
             "  struct fuse_fill_read_data *d1 = ctx->read_ctx;\n"
             "  struct fuse_fill_read_data *d2 = ctx->read_ctx;\n"
             "  if (d1->ia) {\n"
             "    d1->ia->args.end = fuse_read_end;\n"
             "    fuse_simple_request(d2->fch, &d2->ia->args);\n"
             "  }\n"
             "}",
       .where = "fs/fuse/file.c:fuse_iomap_read_submit",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},

      // Point 2b: Double load from file->private_data and from list without del.
      // point2_double_load_file_private_data
      {.was = "static int fuse_file_open_cb(struct file *file) {\n"
              "  struct fuse_file *ff = file->private_data;\n"
              "  return ff ? 0 : -12;\n"
              "}",
       .is = "static int fuse_file_open_cb(struct file *file) {\n"
             "  struct fuse_file *ff1 = file->private_data;\n"
             "  struct fuse_file *ff2 = file->private_data;\n"
             "  if (ff1 && ff2) {\n"
             "    ff1->args->release_args.args.end = fuse_release_end;\n"
             "    fuse_simple_request(ff2->fch, "
             "&ff2->args->release_args.args);\n"
             "  }\n"
             "  return 0;\n"
             "}",
       .where = "fs/fuse/file.c:fuse_file_open_cb",
       .reason = "sets end of arguments that others may have"},

      // point2_double_load_list_without_del
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void double_send_from_list(struct fuse_chan *fch) {\n"
             "  struct fuse_writepage_args *w1 = list_first_entry_or_null(\n"
             "      &fch->bg_queue, struct fuse_writepage_args, list);\n"
             "  struct fuse_writepage_args *w2 = list_first_entry_or_null(\n"
             "      &fch->bg_queue, struct fuse_writepage_args, list);\n"
             "  if (w1 && w2) {\n"
             "    fuse_simple_background(fch, &w1->ia.args, 0);\n"
             "    fuse_simple_background(fch, &w2->ia.args, 0);\n"
             "  }\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/dev.c:fuse_args_to_req",
       .reason = "sends arguments that others may have"},

      // Point 3: Opaque slot type consistency (read_ctx, private_data,
      // ring_entry, io_uring_cmd.pdu, unverified callback void * param).
      // point3_opaque_slot_type_mismatch
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "void poison_read_ctx(struct iomap_read_folio_ctx *ctx,\n"
             "                     struct fuse_io_args *ia) {\n"
             "  ctx->read_ctx = ia;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:poison_read_ctx",
       .reason =
           "incompatible store into opaque slot iomap_read_folio_ctx.read_ctx"},

      // point3_wrong_store_file_private_data
      {.was = "static int fuse_file_open_cb(struct file *file) {\n"
              "  struct fuse_file *ff = file->private_data;\n"
              "  return ff ? 0 : -12;\n"
              "}",
       .is = "static int fuse_file_open_cb(struct file *file) {\n"
             "  struct fuse_file *ff = file->private_data;\n"
             "  struct fuse_io_args *ia = kzalloc_noprof(sizeof(*ia), 0);\n"
             "  if (ia) file->private_data = ia;\n"
             "  return ff ? 0 : -12;\n"
             "}",
       .where = "fs/fuse/file.c:fuse_file_open_cb",
       .reason = "incompatible store into opaque slot file.private_data"},

      // point3_wrong_store_ring_entry
      {.was = "  req->ring_entry = ent;",
       .is = "  req->ring_entry = req;",
       .where = "fs/fuse/dev.c:uring_set_ent",
       .reason = "incompatible store into opaque slot fuse_req.ring_entry"},

      // point3_pdu_two_cast_types
      {.was = "  struct fuse_uring_pdu *pdu = io_uring_cmd_to_pdu(cmd, struct "
              "fuse_uring_pdu);\n"
              "  struct fuse_ring_ent *e = req->ring_entry;",
       .is = "  struct fuse_uring_pdu *pdu = io_uring_cmd_to_pdu(cmd, struct "
             "fuse_uring_pdu);\n"
             "  struct fuse_ring_ent *bad_pdu = io_uring_cmd_to_pdu(cmd, "
             "struct fuse_ring_ent);\n"
             "  struct fuse_ring_ent *e = bad_pdu ? bad_pdu : "
             "req->ring_entry;",
       .where = "fs/fuse/dev.c:uring_get_ent",
       .reason = "disallowed pointer cast on tracked type"},

      // point3_unverified_cb_void_param
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "static void bad_void_cb(void *p) {\n"
             "  struct fuse_fill_read_data *d = p;\n"
             "  if (d && d->ia) fuse_send_readpages(d->ia, d->fch, 0);\n"
             "}\n"
             "void call_bad_void_cb(void *raw) { bad_void_cb(raw); }\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:call_bad_void_cb",
       .reason =
           "incompatible store into opaque slot cb_param:fs/fuse/file.c:bad_void_cb"},

      // Point 4a: Double asynchronous send of the same fuse_args.
      // point4_double_async_send
      {.was = "  if (fuse_simple_notify_reply(fch, &ia->args) != 0)\n"
              "    fuse_read_end(&ia->args, -107);",
       .is = "  int err = fuse_simple_notify_reply(fch, &ia->args);\n"
             "  if (!err) fuse_simple_background(fch, &ia->args, 0);\n"
             "  if (err) fuse_read_end(&ia->args, err);",
       .where = "fs/fuse/dev.c:fuse_args_to_req",
       .reason = "may send more than once"},

      // Point 4b: Reuse/modify fuse_args after async send succeeded.
      // point4_reuse_after_async_send
      {.was = "  if (fuse_simple_notify_reply(fch, &ia->args) != 0)\n"
              "    fuse_read_end(&ia->args, -107);",
       .is = "  int err = fuse_simple_notify_reply(fch, &ia->args);\n"
             "  ia->args.opcode = 7;\n"
             "  if (err) fuse_read_end(&ia->args, err);",
       .where = "fs/fuse/file.c:fuse_retrieve",
       .reason = "modifies object after async send"},

      // Point 5: Unlisted expression form (__builtin_choose_expr).
      // point5_unlisted_expr_default_refusal
      {.was = "    err = (int)fuse_simple_request(fch, &ia->args);",
       .is = "    err = (int)fuse_simple_request(\n"
             "        fch, __builtin_choose_expr(1, &ia->args, &ia->args));",
       .where = "fs/fuse/file.c:fuse_read",
       .reason = "unsupported C form ChooseExpr on tracked object"},

      // External caller: recursion, calling read_folio_range after submit_read,
      // and passing ctx to an unknown external function.
      // ext_caller_recursive
      {.was = "  if (ask()) {\n    iomap_readahead(&ctx);",
       .is = "  if (ask()) {\n    iomap_readahead(&ctx);",
       .where = "fs/fuse/file.c:fuse_send_readpages",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request",
       .caller_was = "  if (ctx->ops->submit_read) ctx->ops->submit_read(ctx);",
       .caller_is = "  if (ask()) iomap_readahead(ctx);\n"
                    "  if (ctx->ops->submit_read) ctx->ops->submit_read(ctx);"},
      // ext_caller_read_after_consume
      {.was = "  if (ask()) {\n    iomap_readahead(&ctx);",
       .is = "  if (ask()) {\n    iomap_readahead(&ctx);",
       .where = "fs/fuse/file.c:fuse_send_readpages",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request",
       .caller_was = "  if (ctx->ops->submit_read) ctx->ops->submit_read(ctx);",
       .caller_is = "  if (ctx->ops->submit_read) ctx->ops->submit_read(ctx);\n"
                    "  ctx->ops->read_folio_range(ctx);"},
      // ext_caller_unknown_helper
      {.was = "  if (ask()) {\n    iomap_readahead(&ctx);",
       .is = "  if (ask()) {\n    iomap_readahead(&ctx);",
       .where = "fs/fuse/file.c:fuse_send_readpages",
       .reason = "sets end on object after async send",
       .caller_was = "  if (ctx->ops->submit_read) ctx->ops->submit_read(ctx);",
       .caller_is = "  void ext_unknown(struct iomap_read_folio_ctx *);\n"
                    "  ext_unknown(ctx);\n"
                    "  if (ctx->ops->submit_read) ctx->ops->submit_read(ctx);"},
      // ctx_var_disallowed_copy_use
      {.was = "  if (ask()) {\n    iomap_readahead(&ctx);",
       .is = "  (void)(__extension__ ctx).cur_folio;\n"
             "  struct iomap_read_folio_ctx c2 = ctx; (void)c2;\n"
             "  if (ask()) {\n    iomap_readahead(&ctx);",
       .where = "fs/fuse/file.c:fuse_send_readpages",
       .reason = "sets end on object after async send"},
      // Using data.ia after iomap_readahead already consumed it.
      // use_data_ia_after_iomap_consume
      {.was = "  if (ask()) {\n    iomap_readahead(&ctx);",
       .is = "  data.ia = fuse_io_alloc();\n"
             "  if (ask()) {\n    iomap_readahead(&ctx);\n"
             "    if (data.ia) fuse_simple_request(fch, &data.ia->args);",
       .where = "fs/fuse/file.c:fuse_readahead",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},
      // Point 1: child first, owner second + unknown owner pair.
      // point1_child_before_owner_and_unknown_owner
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "static void child_then_owner(struct fuse_chan *fch,\n"
             "                             struct fuse_io_args *ia,\n"
             "                             struct fuse_fill_read_data *d) {\n"
             "  if (d->ia) d->ia->args.end = fuse_read_end;\n"
             "  fuse_simple_request(fch, &ia->args);\n"
             "}\n"
             "static void two_owners(struct fuse_chan *fch,\n"
             "                       struct fuse_fill_read_data *a,\n"
             "                       struct fuse_fill_read_data *b) {\n"
             "  if (a->ia) a->ia->args.end = fuse_read_end;\n"
             "  if (b->ia) fuse_simple_request(fch, &b->ia->args);\n"
             "}\n"
             "void call_child_owner(struct fuse_chan *fch) {\n"
             "  struct fuse_fill_read_data d = {}, *u;\n"
             "  d.ia = fuse_io_alloc();\n"
             "  if (d.ia) child_then_owner(fch, d.ia, &d);\n"
             "  two_owners(fch, u, &d);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:child_then_owner",
       .reason =
           "may pass armed or unknown end to fs/fuse/dev.c:fuse_simple_request"},
      // Point 1: passing unknown tracked pointer alongside another tracked arg.
      // point1_unknown_tracked_arg_pair
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "static void arm_and_send_u(struct fuse_chan *fch,\n"
             "                           struct fuse_args *p,\n"
             "                           struct fuse_args *q) {\n"
             "  p->end = fuse_read_end;\n"
             "  fuse_simple_request(fch, q);\n"
             "}\n"
             "void call_unknown_pair(struct fuse_chan *fch) {\n"
             "  struct fuse_args a = {}, *u;\n"
             "  arm_and_send_u(fch, u, &a);\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:arm_and_send_u",
       .reason = "sets end on object after async send"},
      // Leaking ff->args by returning it (R3.3 U3).
      // return_leaks_clean_owner_field
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "static struct fuse_args *leak_ff_args(struct fuse_file *ff) {\n"
             "  return &ff->args->release_args.args;\n"
             "}\n"
             "void use_leaked_ff(struct fuse_file *ff) {\n"
             "  struct fuse_args *a = leak_ff_args(ff);\n"
             "  a->end = fuse_release_end;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:use_leaked_ff",
       .reason = "sets end of arguments that others may have"},
      // Returning p after storing p into ff->args (R3.3 U2).
      // return_leaks_stored_clean_field
      {.was = "void fuse_retrieve(struct fuse_chan *fch) {",
       .is = "static union fuse_file_args *leak_stored(struct fuse_file *ff) {\n"
             "  union fuse_file_args *p = kzalloc_noprof(sizeof(*p), 0);\n"
             "  if (!p) return (void *)0;\n"
             "  ff->args = p;\n"
             "  return p;\n"
             "}\n"
             "void use_leaked_stored(struct fuse_file *ff) {\n"
             "  union fuse_file_args *u = leak_stored(ff);\n"
             "  if (u) u->release_args.args.end = fuse_release_end;\n"
             "}\n"
             "void fuse_retrieve(struct fuse_chan *fch) {",
       .where = "fs/fuse/file.c:use_leaked_stored",
       .reason = "sets end of arguments that others may have"},
  }));

}  // namespace
}  // namespace dcfs

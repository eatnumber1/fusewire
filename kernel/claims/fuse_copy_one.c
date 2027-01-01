// SPDX-License-Identifier: GPL-2.0-only
/* What fuse_copy_one leaves alone: claims for the prover of bedrock about the
 * copy between the daemon and fs/fuse. This is compiled as a file of the
 * kernel's fs/fuse and is in no program of fusewire.
 *
 * The claims watch any one byte that is no part of what the copy is given, and
 * say that it stays as it was. There are three, as what the copy is given
 * differs: from the daemon, to the daemon, and into a pipe.
 */
#include "dev_uring_i.h"
#if __has_include("dev.h")
#include "args.h"
#include "dev.h"
#else
#include "fuse_dev_i.h"
#include "fuse_i.h"
#endif
#include <linux/file.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/pipe_fs_i.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/splice.h>
#include <linux/swap.h>
#include <linux/uio.h>

#include "fuse_trace.h"

/* The byte, what it was, the state of the copy, and the buffers of a splice
 * with their number. Each is the address of an object of which nothing is said,
 * so it may be any. An address is in no memory: so no byte that is copied can
 * overwrite what the claims know, and none has to be said to lie apart from it.
 */
extern char watched_place[];
extern char was_place[];
extern struct fuse_copy_state state_place[];
extern struct pipe_buffer buffers_place[];
extern char count_place[];
static __always_inline unsigned long number_of(const void *place) {
  return (unsigned long)place;
}
#define WATCHED ((const char *)watched_place)
#define WAS ((char)number_of(was_place))
#define STATE ((struct fuse_copy_state *)state_place)
#define BUFFERS ((struct pipe_buffer *)buffers_place)
#define COUNT ((unsigned int)number_of(count_place))
/* The most that a pipe can have: round_pipe_size takes no more than 2^31 bytes
 * of pages, also from an admin.
 */
#define MOST_BUFFERS (1u << (31 - PAGE_SHIFT))
#define BUFFERS_SIZE (MOST_BUFFERS * sizeof(struct pipe_buffer))

/* The address is right for what is there. */
#define IS_ALIGNED_RIGHT(place) \
  ((unsigned long)(place) % _Alignof(typeof(*(place))) == 0)

/* Nothing is a part of another. What is empty is a part of nothing. */
static __always_inline bool are_apart(const void *one, unsigned long size,
                                      const void *other,
                                      unsigned long other_size) {
  unsigned long start = (unsigned long)one;
  unsigned long other_start = (unsigned long)other;

  return !size ||
         (other_start - start >= size && start - other_start >= other_size);
}
/* The byte is no part of it, and it is no part of the copy state. */
static __always_inline bool is_clear(const void *start, unsigned long size) {
  return (unsigned long)WATCHED - (unsigned long)start >= size &&
         are_apart(start, size, STATE, sizeof(*STATE));
}

#define IS_SPLICED(cs) ((cs)->write && (cs)->pipebufs)

/* Stand-in for what else is called, and for what other threads do meanwhile. It
 * may change any memory but the byte and the copy state, which is this thread's
 * own: each is as the call found it.
 *
 * So is the size of a pipe that is spliced to. Only pipe_set_size changes it,
 * with pipe->mutex, in a pipe that a descriptor names. Owed by the two callers
 * of do_splice_read, each for its own reason: splice_file_to_pipe has that
 * lock, and no descriptor names the pipe of splice_direct_to_actor, which is
 * current->splice_pipe. (vfs_splice_read gives what its caller was given.)
 */
int elsewhere(struct fuse_req *req, struct pipe_buffer *pipebufs,
              struct pipe_buffer *currbuf, struct pipe_inode_info *pipe,
              unsigned long nr_segs, unsigned int len, unsigned int offset,
              bool write, unsigned int max_usage, char before);
int elsewhere(struct fuse_req *req, struct pipe_buffer *pipebufs,
              struct pipe_buffer *currbuf, struct pipe_inode_info *pipe,
              unsigned long nr_segs, unsigned int len, unsigned int offset,
              bool write, unsigned int max_usage, char before) {
  return 0;
}
bool elsewhere_then(struct fuse_req *req, struct pipe_buffer *pipebufs,
                    struct pipe_buffer *currbuf, struct pipe_inode_info *pipe,
                    unsigned long nr_segs, unsigned int len,
                    unsigned int offset, bool write, unsigned int max_usage,
                    char before, int returned);
bool elsewhere_then(struct fuse_req *req, struct pipe_buffer *pipebufs,
                    struct pipe_buffer *currbuf, struct pipe_inode_info *pipe,
                    unsigned long nr_segs, unsigned int len,
                    unsigned int offset, bool write, unsigned int max_usage,
                    char before, int returned) {
  const struct fuse_copy_state *cs = STATE;

  return *WATCHED == before && cs->req == req && cs->pipebufs == pipebufs &&
         cs->currbuf == currbuf && cs->pipe == pipe && cs->nr_segs == nr_segs &&
         cs->len == len && cs->offset == offset && cs->write == write &&
         (!IS_SPLICED(cs) || pipe->max_usage == max_usage);
}
#define ELSEWHERE                                                     \
  elsewhere(STATE->req, STATE->pipebufs, STATE->currbuf, STATE->pipe, \
            STATE->nr_segs, STATE->len, STATE->offset, STATE->write,  \
            IS_SPLICED(STATE) ? STATE->pipe->max_usage : 0, *WATCHED)

/* Stand-in for kmap_local_page: where the kernel has a page of the daemon's, or
 * of a pipe. Such a page is no part of what the claims are about. Owed by who
 * gives the pages: pin_user_pages, alloc_page and the owner of the pipe.
 */
char *maps(void);
char *maps(void) { return NULL; }
bool maps_then(const char *returned);
bool maps_then(const char *returned) {
  return is_clear(returned, PAGE_SIZE) &&
         (!IS_SPLICED(STATE) ||
          are_apart(returned, PAGE_SIZE, STATE->pipe, sizeof(*STATE->pipe)));
}
struct page *finds(void);
struct page *finds(void) { return NULL; }
/* Where in its page the daemon's buffer starts. */
size_t starts(void);
size_t starts(void) { return 0; }
bool starts_then(size_t returned);
bool starts_then(size_t returned) { return returned < PAGE_SIZE; }
static __always_inline ssize_t gets(struct page **page, size_t *off) {
  int got = ELSEWHERE;

  *page = finds();
  *off = starts();
  return got <= (int)(PAGE_SIZE - *off) ? got : -EFAULT;
}
/* BUG_ON returns only where its condition is false: else the kernel stops. The
 * one here is that the buffers of fuse_dev_splice_write are all used up, and
 * more is asked for. That it never stops is owed by who sees to the lengths:
 * fuse_dev_splice_write, whose buffers have the `len` bytes that it says;
 * fuse_dev_do_write, for the header; fuse_copy_out_args, for an answer, of
 * which the claims goes_on_* show it; and each fuse_notify_*, for what it
 * reads.
 */
void stops_if(bool is_wrong);
void stops_if(bool is_wrong) {}
bool stops_if_then(bool is_wrong);
bool stops_if_then(bool is_wrong) { return !is_wrong; }

#undef BUG_ON
#define BUG_ON(condition) stops_if(condition)
#undef alloc_page
#define alloc_page(flags) (ELSEWHERE, finds())
#undef clear_bit
#define clear_bit(bit, flags) ((void)(*(flags) &= ~(1ul << (bit))))
#undef flush_dcache_page
#define flush_dcache_page(page) ((void)0)
#define iov_iter_get_pages2(iter, page, size, count, off) gets(page, off)
#define kmap_local_page(page) ((void *)maps())
#undef kunmap_local
#define kunmap_local(address) ((void)0)
#define pipe_buf_confirm(pipe, buf) ELSEWHERE
#define put_page(page) ((void)ELSEWHERE)
#undef set_bit
#define set_bit(bit, flags) ((void)(*(flags) |= 1ul << (bit)))
#define set_page_dirty_lock(page) ((void)ELSEWHERE)
#undef spin_lock
#define spin_lock(held) ((void)ELSEWHERE)
#undef spin_unlock
#define spin_unlock(held) ((void)ELSEWHERE)
#undef test_bit
#define test_bit(bit, flags) ((bool)(*(flags) >> (bit) & 1))

#include "dev.c"

/* What the copy is given beside `val`: its state, and the request. Owed, as all
 * that is_given asks, by the callers of fuse_copy_one.
 */
static __always_inline bool has_parts(const struct fuse_copy_state *cs) {
  return cs == STATE && IS_ALIGNED_RIGHT(cs) && IS_ALIGNED_RIGHT(cs->req) &&
         (unsigned long)WATCHED - (unsigned long)cs >= sizeof(*cs) &&
         (!cs->req || is_clear(cs->req, sizeof(*cs->req)));
}
/* The rest of the page is in the page. */
static __always_inline bool is_in_page(const struct fuse_copy_state *cs) {
  return cs->len <= PAGE_SIZE && cs->offset <= PAGE_SIZE - cs->len;
}

static __always_inline bool goes_from_daemon(const struct fuse_copy_state *cs) {
  return !cs->write;
}
static __always_inline bool goes_to_daemon(const struct fuse_copy_state *cs) {
  return cs->write && !cs->pipebufs && !cs->currbuf && is_in_page(cs);
}
/* As many buffers are full as the pipe has room for, at most. */
static __always_inline bool goes_to_pipe(const struct fuse_copy_state *cs) {
  const struct pipe_buffer *now = cs->currbuf;

  return cs->write && cs->pipebufs && cs->pipebufs == BUFFERS + cs->nr_segs &&
         cs->nr_segs <= cs->pipe->max_usage && cs->pipe->max_usage <= COUNT &&
         is_in_page(cs) &&
         (!now || (is_clear(now, sizeof(*now)) &&
                   are_apart(now, sizeof(*now), cs->pipe, sizeof(*cs->pipe))));
}
static __always_inline bool has_pipe(const struct fuse_copy_state *cs) {
  const struct pipe_inode_info *pipe = cs->pipe;

  return COUNT <= MOST_BUFFERS && IS_ALIGNED_RIGHT(BUFFERS) &&
         IS_ALIGNED_RIGHT(pipe) && is_clear(BUFFERS, BUFFERS_SIZE) &&
         are_apart(pipe, sizeof(*pipe), cs, sizeof(*cs)) &&
         are_apart(BUFFERS, BUFFERS_SIZE, pipe, sizeof(*pipe)) &&
         (!cs->req ||
          are_apart(pipe, sizeof(*pipe), cs->req, sizeof(*cs->req)));
}

#define OF_COPY(name, holds)                                            \
  bool name(struct fuse_copy_state *cs, void *val, unsigned int size);  \
  bool name(struct fuse_copy_state *cs, void *val, unsigned int size) { \
    return holds;                                                       \
  }
/* A claim about a copy that `goes` and whose other parts are as `parts` says:
 * the byte is as it was. NAME_is_given is what it takes for granted; the others
 * are what holds at each turn of the loop. They are apart as the solver answers
 * each alone.
 */
#define LEAVES(name, goes, parts)                                          \
  OF_COPY(name##_goes, cs == STATE && goes(cs))                            \
  OF_COPY(name##_has_parts, has_parts(cs) && (parts))                      \
  OF_COPY(name##_keeps, *WATCHED == WAS)                                   \
  OF_COPY(name##_is_given, cs == STATE && goes(cs) && has_parts(cs) &&     \
                               (parts) && *WATCHED == WAS)                 \
  OF_COPY(name, (fuse_copy_one(cs, val, size), *WATCHED == WAS))           \
  /* Each a little wrong, to see that the prover finds it. */              \
  OF_COPY(name##_changed, (fuse_copy_one(cs, val, size), *WATCHED != WAS)) \
  OF_COPY(name##_without_error, fuse_copy_one(cs, val, size) == 0)

/* Here `val` is written to. In the other two it may be anywhere, and the byte a
 * part of it: what is copied from is left as it was.
 */
LEAVES(copy_from_daemon, goes_from_daemon, is_clear(val, size))
LEAVES(copy_to_daemon, goes_to_daemon, true)
LEAVES(copy_to_pipe, goes_to_pipe, has_pipe(cs))

/* A whole object of this size is there. Only a predicate can say so. */
bool bedrock_is_object(const void *place, size_t size);
#define IS_OBJECT(place) \
  (bedrock_is_object(place, sizeof(*(place))) && IS_ALIGNED_RIGHT(place))

/* An allocation of the kernel's, in its half of the addresses. */
static bool is_allocated(const void *memory) {
  return (unsigned long)memory >= 0xfful << 56 &&
         (unsigned long)memory < -1ul << PAGE_SHIFT;
}

/* States that a kernel has when a copy begins: for a request or for none yet,
 * and in either direction. `page` is where the kernel has a page of the
 * daemon's or a new one, and `user` an address of the daemon's.
 */
#define STATES                                                                \
  struct fuse_copy_state *cs, struct fuse_req *req,                           \
      struct pipe_inode_info *pipe, char *page, char *val, unsigned int size, \
      const char *user, bool has_req, bool goes_out

/* Owed by the allocators, by who gives a page, and by the callers of
 * fuse_copy_one, whose `val` is a part of a request, of its args or of their
 * own stack. The byte is any that is no part of these.
 */
bool are_allocations(STATES);
bool are_allocations(STATES) {
  return cs == STATE && IS_OBJECT(cs) && IS_OBJECT(req) && IS_OBJECT(pipe) &&
         bedrock_is_object(WATCHED, 1) && *WATCHED == WAS && is_allocated(cs) &&
         is_allocated(req) && is_allocated(pipe) && is_allocated(page) &&
         is_allocated(BUFFERS) &&
         (unsigned long)WATCHED - (unsigned long)cs >= sizeof(*cs) &&
         is_clear(req, sizeof(*req)) && is_clear(page, PAGE_SIZE) &&
         is_clear(pipe, sizeof(*pipe)) && is_clear(val, size) &&
         are_apart(pipe, sizeof(*pipe), cs, sizeof(*cs)) &&
         are_apart(pipe, sizeof(*pipe), req, sizeof(*req)) &&
         are_apart(page, PAGE_SIZE, pipe, sizeof(*pipe)) &&
         IS_ALIGNED_RIGHT(BUFFERS) && is_clear(BUFFERS, BUFFERS_SIZE) &&
         are_apart(BUFFERS, BUFFERS_SIZE, pipe, sizeof(*pipe)) &&
         pipe->max_usage == COUNT && COUNT <= MOST_BUFFERS;
}

static __always_inline bool is_granted(const struct fuse_copy_state *cs,
                                       const char *page, const char *user) {
  return maps_then(page) && starts_then(offset_in_page(user)) &&
         stops_if_then(false) &&
         elsewhere_then(cs->req, cs->pipebufs, cs->currbuf, cs->pipe,
                        cs->nr_segs, cs->len, cs->offset, cs->write,
                        IS_SPLICED(cs) ? cs->pipe->max_usage : 0, *WATCHED, 0);
}

/* As fuse_dev_read, fuse_dev_write and the ring begin one. */
bool granted_of_a_copy(STATES);
bool granted_of_a_copy(STATES) {
  fuse_copy_init(cs, goes_out, NULL);
  if (has_req) cs->req = req;
  return is_granted(cs, page, user) &&
         (goes_out ? copy_to_daemon_is_given(cs, val, size)
                   : copy_from_daemon_is_given(cs, val, size));
}
/* As fuse_dev_splice_read begins one, and fuse_dev_splice_write, whose buffers
 * are full.
 */
bool granted_of_a_splice(STATES);
bool granted_of_a_splice(STATES) {
  fuse_copy_init(cs, goes_out, NULL);
  cs->pipebufs = BUFFERS;
  cs->pipe = pipe;
  if (!goes_out) cs->nr_segs = COUNT;
  if (has_req) cs->req = req;
  return is_granted(cs, page, user) &&
         (goes_out ? copy_to_pipe_is_given(cs, val, size)
                   : copy_from_daemon_is_given(cs, val, size));
}

/* All that the proofs come to, to compare one kernel's with another's. */
bool every_claim(struct fuse_copy_state *cs, void *val, unsigned int size);
bool every_claim(struct fuse_copy_state *cs, void *val, unsigned int size) {
  return copy_from_daemon_is_given(cs, val, size) &&
         copy_to_daemon_is_given(cs, val, size) &&
         copy_to_pipe_is_given(cs, val, size) &&
         copy_from_daemon(cs, val, size) && copy_to_daemon(cs, val, size) &&
         copy_to_pipe(cs, val, size) && maps_then(val) && starts_then(size) &&
         elsewhere_then(cs->req, cs->pipebufs, cs->currbuf, cs->pipe,
                        cs->nr_segs, cs->len, cs->offset, cs->write,
                        cs->pipe->max_usage, *WATCHED, 0);
}

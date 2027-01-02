// SPDX-License-Identifier: GPL-2.0-only
/* That a COMMIT_AND_FETCH of a ring ends the request that it names: a claim for
 * the prover of bedrock about fuse_uring_commit_fetch, and fuse_uring_commit
 * and fuse_uring_req_end in it. This is compiled as a file of the kernel's
 * fs/fuse and is in no program of fusewire.
 *
 * The daemon may give any command and any header. A comment with `Owed` says
 * what is left to prove, and of whom.
 */
#if __has_include("dev.h")
#include "args.h"
#include "dev.h"
#include "dev_uring_i.h"
#define OWNER fuse_chan
#else
#include "dev_uring_i.h"
#include "fuse_dev_i.h"
#include "fuse_i.h"
#define OWNER fuse_conn
#endif
#include <linux/bitmap.h>
#include <linux/fs.h>
#include <linux/io_uring/cmd.h>

#include "fuse_trace.h"

/* The entry of the ring that has the request, and its queue. Each is the
 * address of an object of which nothing is said, so it may be any, and it is in
 * no memory that could change.
 */
extern struct fuse_ring_ent entry_place[];
extern struct fuse_ring_queue queue_place[];
#define ENTRY ((struct fuse_ring_ent *)entry_place)
#define QUEUE ((struct fuse_ring_queue *)queue_place)

/* What the command has done so far. */
struct seen {
  struct fuse_req *found; /* the request that it names, or NULL */
  u64 found_unique;       /* its unique, as it was when it was found */
  u64 asked_unique;       /* the commit_id, as it was read */
  struct fuse_req *ended; /* the last one that was ended */
  unsigned int times;     /* as often was one ended */
} seen;

/* Neither is a part of the other. This has no branches, which would be ways to
 * follow.
 */
static __always_inline int are_apart(const void *one, unsigned long size,
                                     const void *other,
                                     unsigned long other_size) {
  unsigned long start = (unsigned long)one;
  unsigned long other_start = (unsigned long)other;

  return (int)(start - other_start >= other_size) &
         (int)(other_start - start >= size);
}
#define ARE_APART(one, other) \
  are_apart(one, sizeof(*(one)), other, sizeof(*(other)))

/* Stand-in for what else is called, and for what other threads do meanwhile. It
 * may change any memory but what the claim knows, which is in no memory of a
 * kernel's, and of which queue the entry is. What it returns may be anything.
 *
 * Owed by who stores fuse_ring_ent.queue: once it is set it never changes.
 */
#define KNOWN                                                 \
  struct fuse_req *found, u64 found_unique, u64 asked_unique, \
      struct fuse_req *ended, unsigned int times
int elsewhere(KNOWN);
int elsewhere(KNOWN) { return 0; }
bool elsewhere_then(KNOWN, int returned);
bool elsewhere_then(KNOWN, int returned) {
  return (seen.found == found) & (seen.found_unique == found_unique) &
         (seen.asked_unique == asked_unique) & (seen.ended == ended) &
         (seen.times == times) & (ENTRY->queue == QUEUE);
}
#define ELSEWHERE                                                         \
  elsewhere(seen.found, seen.found_unique, seen.asked_unique, seen.ended, \
            seen.times)

/* Stand-in for fuse_request_find, of which the claims finds_* show that it
 * gives one with this `unique`. Owed by fuse_uring_add_req_to_ring_ent: one
 * that is in the table of a queue has an entry of it.
 */
struct fuse_req *finds(u64 unique);
struct fuse_req *finds(u64 unique) { return NULL; }
bool finds_then(u64 unique, const struct fuse_req *returned);
bool finds_then(u64 unique, const struct fuse_req *returned) {
  return !returned ||
         (returned->in.h.unique == unique && returned->ring_entry == ENTRY &&
          ARE_APART(returned, &seen) && ARE_APART(returned, ENTRY));
}
static __always_inline struct fuse_req *looks_for(u64 unique) {
  struct fuse_req *found = finds(unique);

  if (found) seen.found_unique = found->in.h.unique;
  seen.asked_unique = unique;
  seen.found = found;
  return found;
}
/* What the daemon wrote as the header. */
u64 any_number(void);
u64 any_number(void) { return 0; }
/* A macro, so that the write is one of who asks for it, in each release. */
#define GIVES_HEADER(to)                                                \
  do {                                                                  \
    u64 number_ = any_number();                                         \
                                                                        \
    *(struct fuse_out_header *)(void *)(to) = (struct fuse_out_header){ \
        .len = (u32)number_,                                            \
        .error = (s32)(number_ >> 32),                                  \
        .unique = any_number(),                                         \
    };                                                                  \
  } while (0)
static __always_inline void ends(struct fuse_req *req) {
  seen.ended = req;
  seen.times++;
  (void)ELSEWHERE;
}

/* A call goes to a stand-in, and the function of that name stays as it is: in
 * front of its parameters, the first word is `struct`.
 */
#define SECOND(first, second, ...) second
#define CHOOSE(...) SECOND(__VA_ARGS__)
#define JOIN(one, other) one##other
#define WHEN_struct ~, DEFINES,
#define IF_CALLED(first, then) CHOOSE(JOIN(WHEN_, first), then, )
#define DEFINES(name, ...) name(__VA_ARGS__)
#define CHANGES(name, ...) ELSEWHERE
/* Only the header of an answer is copied to one of these. */
#define IS_HEADER(to)                       \
  (!__builtin_strcmp(#to, "&out_header") || \
   !__builtin_strcmp(#to, "&req->out.h"))
#define COPIES(name, entry, type, to, size) \
  ({                                        \
    int err_ = ELSEWHERE;                   \
                                            \
    if (IS_HEADER(to)) GIVES_HEADER(to);    \
    err_;                                   \
  })
#define copy_header_from_ring(a, ...) \
  IF_CALLED(a, COPIES)(copy_header_from_ring, a, __VA_ARGS__)
#define fuse_request_bg_finish(...) ((void)ELSEWHERE)
#define fuse_request_end(req) ends(req)
#define fuse_request_find(fpq, unique) looks_for(unique)
#define fuse_uring_cmd_index_ok(a, ...) \
  IF_CALLED(a, CHANGES)(fuse_uring_cmd_index_ok, a, __VA_ARGS__)
#define fuse_uring_copy_from_ring(a, ...) \
  IF_CALLED(a, CHANGES)(fuse_uring_copy_from_ring, a, __VA_ARGS__)
#define fuse_uring_flush_bg(a) IF_CALLED(a, CHANGES)(fuse_uring_flush_bg, a)
/* These two are of the next request, which the entry has after this one. */
#define fuse_uring_get_next_fuse_req(a, ...) \
  IF_CALLED(a, CHANGES)(fuse_uring_get_next_fuse_req, a, __VA_ARGS__)
#define fuse_uring_next_fuse_req(a, ...) \
  IF_CALLED(a, CHANGES)(fuse_uring_next_fuse_req, a, __VA_ARGS__)
#define fuse_uring_prepare_cancel(a, ...) \
  IF_CALLED(a, CHANGES)(fuse_uring_prepare_cancel, a, __VA_ARGS__)
#define fuse_uring_recycle_buffer(a) \
  IF_CALLED(a, CHANGES)(fuse_uring_recycle_buffer, a)
#define fuse_uring_send(a, ...) \
  IF_CALLED(a, CHANGES)(fuse_uring_send, a, __VA_ARGS__)
#define zero_copy_unregister(a, ...) \
  IF_CALLED(a, CHANGES)(zero_copy_unregister, a, __VA_ARGS__)
#undef clear_bit
#define clear_bit(bit, flags) ((void)(*(flags) &= ~(1ul << (bit))))
/* As Linux 6.18 to 7.1 copy it. */
#define copy_from_user(to, from, size) \
  ((unsigned long)COPIES(copy_from_user, , , to, size))
/* These change the links of lists alone, which only the stand-ins read. Owed by
 * the lock of the queue: until the command has read ring_entry, it stays.
 */
#define list_del_init(entry) ((void)0)
#define list_move(entry, head) ((void)0)
#undef pr_info
#define pr_info(...) ((void)0)
#undef pr_info_ratelimited
#define pr_info_ratelimited(...) ((void)0)
#undef pr_warn_once
#define pr_warn_once(...) ((void)0)
#undef pr_warn_ratelimited
#define pr_warn_ratelimited(...) ((void)0)
/* As a plain read, whose type the prover uses. Each is read once, so others
 * that change it meanwhile are seen as before the read.
 */
#undef READ_ONCE
#define READ_ONCE(place) (*(typeof(place) *)&(place))
#undef spin_lock
#define spin_lock(lock) ((void)ELSEWHERE)
#undef spin_unlock
#define spin_unlock(lock) ((void)ELSEWHERE)
#undef test_bit
#define test_bit(bit, flags) ((bool)(*(flags) >> (bit) & 1))
#undef WARN_ON_ONCE
#define WARN_ON_ONCE(condition) (!!(condition))

#include "dev_uring.c"

/* What the claims are given: nothing was done yet, and what they know is no
 * part of the entry and its queue.
 */
#define OF_COMMIT struct io_uring_cmd *cmd, int issue_flags, struct OWNER *owner
bool begins(OF_COMMIT);
bool begins(OF_COMMIT) {
  return !seen.found && !seen.times && ENTRY->queue == QUEUE &&
         ARE_APART(ENTRY, &seen) && ARE_APART(QUEUE, &seen) &&
         ARE_APART(ENTRY, QUEUE);
}

#define OF_ITS_ERROR(name, holds)                               \
  bool name(OF_COMMIT);                                         \
  bool name(OF_COMMIT) {                                        \
    int err = fuse_uring_commit_fetch(cmd, issue_flags, owner); \
                                                                \
    return holds;                                               \
  }
/* The request that it names was ended, and only once. */
#define IS_ENDED                                                     \
  ((seen.found != NULL) & (seen.found_unique == seen.asked_unique) & \
   (seen.ended == seen.found) & (seen.times == 1))
/* With these errors it is refused before it has the request. */
#define IS_REFUSED ((err == -EINVAL) | (err == -ENOENT) | (err == -ENOTCONN))

/* The error of the command tells whether it has ended its request: not with
 * IS_REFUSED, and always without, as with 0 and with EIO. So the daemon is not
 * told where it was ended with an error, as the header was wrong.
 */
OF_ITS_ERROR(commit_tells_whether_its_request_has_ended,
             (IS_REFUSED & !seen.found & !seen.times) |
                 (!IS_REFUSED & IS_ENDED))
/* Each a little wrong, to see that the prover finds it. */
OF_ITS_ERROR(commit_has_ended_its_request, ((void)err, IS_ENDED))
OF_ITS_ERROR(refused_commit_has_ended_none, !err || !seen.times)

/* All that the proofs come to, to compare one kernel's with another's. */
bool every_claim(OF_COMMIT, const struct fuse_req *req);
bool every_claim(OF_COMMIT, const struct fuse_req *req) {
  return begins(cmd, issue_flags, owner) && finds_then(0, req) &&
         commit_tells_whether_its_request_has_ended(cmd, issue_flags, owner);
}

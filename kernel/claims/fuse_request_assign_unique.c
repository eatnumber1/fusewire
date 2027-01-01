// SPDX-License-Identifier: GPL-2.0-only
/* What a request's `unique` is: claims for the prover of bedrock about
 * fuse_request_assign_unique and what numbers a FORGET. This is compiled as a
 * file of the kernel's fs/fuse and is in no program of fusewire.
 *
 * An INTERRUPT has the unique of its request with FUSE_INT_REQ_BIT, and a
 * NOTIFY_REPLY the one that the daemon gave: no claim here is about these.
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
#include <linux/init.h>
#include <linux/miscdevice.h>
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

static bool is_even(const struct fuse_iqueue *fiq) {
  return !(fiq->reqctr & FUSE_INT_REQ_BIT);
}

/* The queue has numbered fewer than 2^62 - 1 requests, from 2 on: at one in
 * each nanosecond, that is 146 years. This is a premise. That the counter
 * begins at 0, and that nothing else writes it, is owed: no claim shows it.
 */
bool has_numbers(const struct fuse_iqueue *fiq);
bool has_numbers(const struct fuse_iqueue *fiq) {
  return is_even(fiq) && fiq->reqctr < FUSE_UNIQUE_RESEND - FUSE_REQ_ID_STEP;
}

/* An object of this type is there, at an address that is right for it. Only a
 * predicate can say so.
 */
bool bedrock_has_object(const void *place, size_t size);
#define HAS_OBJECT(place)                         \
  (bedrock_has_object(place, sizeof(*(place))) && \
   (unsigned long)(place) % _Alignof(typeof(*(place))) == 0)

/* The queue is there. Owed by fuse_get_unique, fuse_read_single_forget and
 * fuse_read_batch_forget.
 */
bool queue_is_there(const struct fuse_iqueue *fiq);
bool queue_is_there(const struct fuse_iqueue *fiq) { return HAS_OBJECT(fiq); }
/* And so is the request, which is no part of it. Owed by fuse_dev_queue_req. */
bool both_are_there(const struct fuse_iqueue *fiq, const struct fuse_req *req);
bool both_are_there(const struct fuse_iqueue *fiq, const struct fuse_req *req) {
  return HAS_OBJECT(fiq) && HAS_OBJECT(req) &&
         (unsigned long)fiq - (unsigned long)req >= sizeof(*req) &&
         (unsigned long)req - (unsigned long)fiq >= sizeof(*fiq);
}

/* Stand-in for a lock of the queue, and for what other threads do meanwhile. It
 * may change any memory, and number more requests.
 */
void elsewhere(const struct fuse_iqueue *fiq);
void elsewhere(const struct fuse_iqueue *fiq) {}

#undef spin_lock
#define spin_lock(held) \
  elsewhere(container_of(held, const struct fuse_iqueue, lock))
#undef spin_unlock
#define spin_unlock(held) spin_lock(held)
/* It only reads. */
#define trace_fuse_request_send(req) ((void)(req))

#include "dev.c"

/* A request's own: not 0, which would make a notification of the answer, no
 * INTERRUPT's, and not marked as sent again.
 */
static bool is_a_requests(u64 unique) {
  return unique != 0 && !(unique & FUSE_INT_REQ_BIT) &&
         !(unique & FUSE_UNIQUE_RESEND);
}

/* A claim: `holds` is true of the `unique` that `numbers` gives a request. */
#define GETS(name, numbers, holds)                           \
  bool name(struct fuse_iqueue *fiq, struct fuse_req *req);  \
  bool name(struct fuse_iqueue *fiq, struct fuse_req *req) { \
    u64 unique;                                              \
                                                             \
    if (req->in.h.opcode == FUSE_NOTIFY_REPLY) return true;  \
    numbers(fiq, req);                                       \
    unique = req->in.h.unique;                               \
    return holds;                                            \
  }

GETS(request_gets_a_unique, fuse_request_assign_unique, is_a_requests(unique))
GETS(request_gets_a_unique_locked, fuse_request_assign_unique_locked,
     is_a_requests(unique))

bool forget_gets_a_unique(struct fuse_iqueue *fiq);
bool forget_gets_a_unique(struct fuse_iqueue *fiq) {
  return is_a_requests(fuse_get_unique_locked(fiq));
}

/* What is taken for granted of a queue: it holds of a new one, and the next
 * number keeps it even, however many there were.
 */
bool granted_of_a_new_queue(struct fuse_iqueue *fiq);
bool granted_of_a_new_queue(struct fuse_iqueue *fiq) {
  fiq->reqctr = 0;
  return has_numbers(fiq);
}
bool granted_of_the_next_number(struct fuse_iqueue *fiq);
bool granted_of_the_next_number(struct fuse_iqueue *fiq) {
  if (!is_even(fiq)) return true;
  fuse_get_unique_locked(fiq);
  return is_even(fiq);
}

/* Each a little wrong, to see that the prover finds it. */
GETS(request_gets_an_interrupts, fuse_request_assign_unique,
     unique &FUSE_INT_REQ_BIT)
GETS(request_gets_an_interrupts_locked, fuse_request_assign_unique_locked,
     unique &FUSE_INT_REQ_BIT)
bool forget_gets_an_interrupts(struct fuse_iqueue *fiq);
bool forget_gets_an_interrupts(struct fuse_iqueue *fiq) {
  return fuse_get_unique_locked(fiq) & FUSE_INT_REQ_BIT;
}
bool has_any_numbers(const struct fuse_iqueue *fiq);
bool has_any_numbers(const struct fuse_iqueue *fiq) { return is_even(fiq); }

/* All that the proofs come to, to compare one kernel's with another's. */
bool every_claim(struct fuse_iqueue *fiq, struct fuse_req *req);
bool every_claim(struct fuse_iqueue *fiq, struct fuse_req *req) {
  return queue_is_there(fiq) && both_are_there(fiq, req) && has_numbers(fiq) &&
         request_gets_a_unique(fiq, req) &&
         request_gets_a_unique_locked(fiq, req) && forget_gets_a_unique(fiq) &&
         granted_of_a_new_queue(fiq) && granted_of_the_next_number(fiq);
}

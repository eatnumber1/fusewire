// SPDX-License-Identifier: GPL-2.0-only
/* That an answer which the kernel takes ends its request: claims for the prover
 * of bedrock about fuse_dev_do_write and fuse_request_find. This is compiled as
 * a file of the kernel's fs/fuse and is in no program of fusewire.
 *
 * The daemon writes any header and any number of bytes. An answer is one whose
 * `unique` is neither 0, which is a notification, nor an INTERRUPT's. A comment
 * with `Owed` says what is left to prove, and of whom.
 */
#include "dev_uring_i.h"
#if __has_include("dev.h")
#include "args.h"
#include "dev.h"
#define OWNER fuse_chan
#define OWNER_OF(fud) ((fud)->chan)
#else
#include "fuse_dev_i.h"
#include "fuse_i.h"
#define OWNER fuse_conn
#define OWNER_OF(fud) ((fud)->fc)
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

/* The header that the daemon wrote, and a request. Each is the address of an
 * object of which nothing is said, so it may be any, and it is in no memory
 * that could change.
 */
extern char unique_place[];
extern char error_place[];
extern char len_place[];
extern struct fuse_req watched_place[];
static __always_inline unsigned long number_of(const void *place) {
  return (unsigned long)place;
}
#define UNIQUE ((u64)number_of(unique_place))
#define IS_ANSWER ((UNIQUE != 0) & !(UNIQUE & FUSE_INT_REQ_BIT))
#define WATCHED ((struct fuse_req *)watched_place)

/* What the write has done so far. */
struct seen {
  struct fuse_req *found; /* the request of the answer, or NULL */
  u64 found_unique;       /* its unique, as it was when it was found */
  struct fuse_req *ended; /* the last one that was ended */
  unsigned int times;     /* as often was one ended */
  unsigned int is_asked;  /* the request was looked for */
  unsigned int is_over;   /* the connection was over when it was to be found */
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
 * may change any memory but what the claims know, which is in no memory of a
 * kernel's. What it returns may be anything.
 */
int elsewhere(struct fuse_req *found, u64 found_unique, struct fuse_req *ended,
              unsigned int times, unsigned int is_asked, unsigned int is_over);
int elsewhere(struct fuse_req *found, u64 found_unique, struct fuse_req *ended,
              unsigned int times, unsigned int is_asked, unsigned int is_over) {
  return 0;
}
bool elsewhere_then(struct fuse_req *found, u64 found_unique,
                    struct fuse_req *ended, unsigned int times,
                    unsigned int is_asked, unsigned int is_over, int returned);
bool elsewhere_then(struct fuse_req *found, u64 found_unique,
                    struct fuse_req *ended, unsigned int times,
                    unsigned int is_asked, unsigned int is_over, int returned) {
  return (seen.found == found) & (seen.found_unique == found_unique) &
         (seen.ended == ended) & (seen.times == times) &
         (seen.is_asked == is_asked) & (seen.is_over == is_over);
}
#define ELSEWHERE                                                  \
  elsewhere(seen.found, seen.found_unique, seen.ended, seen.times, \
            seen.is_asked, seen.is_over)

/* Stand-in for fuse_copy_one, of the header. Owed by it: it returns 0 or an
 * error; and ENOENT only of a request that was given up, which comes from
 * lock_request alone, while the copy state has no request yet.
 */
int copies(const struct fuse_req *req);
int copies(const struct fuse_req *req) { return 0; }
bool copies_first(const struct fuse_req *req);
bool copies_first(const struct fuse_req *req) { return !req; }
bool copies_then(const struct fuse_req *req, int returned);
bool copies_then(const struct fuse_req *req, int returned) {
  return (returned <= 0) & (returned != -ENOENT);
}
static __always_inline void gives_header(void *val) {
  *(struct fuse_out_header *)val =
      (struct fuse_out_header){.len = (u32)number_of(len_place),
                               .error = (s32)number_of(error_place),
                               .unique = UNIQUE};
}

/* Stand-in for fuse_request_find, of which the claims finds_* show this. Owed
 * by who makes requests: none is a part of what the claims know.
 */
struct fuse_req *finds(u64 unique);
struct fuse_req *finds(u64 unique) { return NULL; }
bool finds_then(u64 unique, const struct fuse_req *returned);
bool finds_then(u64 unique, const struct fuse_req *returned) {
  return !returned ||
         (returned->in.h.unique == unique && ARE_APART(returned, &seen));
}
static __always_inline struct fuse_req *looks_for(u64 unique) {
  seen.is_asked = 1;
  seen.found = finds(unique);
  if (seen.found) seen.found_unique = seen.found->in.h.unique;
  return seen.found;
}
static __always_inline void ends(struct fuse_req *req) {
  seen.ended = req;
  seen.times++;
  (void)ELSEWHERE;
}
/* The one lock of fuse_dev_do_write is that of the table of requests. */
static __always_inline void locks(spinlock_t *lock) {
  (void)ELSEWHERE;
  seen.is_over = !container_of(lock, struct fuse_pqueue, lock)->connected;
}

/* The next one in a list. What a list is: as long as the request is ahead, the
 * next one is not the head again. And it is in a request of the kernel's, so
 * that is not at NULL.
 */
struct list_head *steps(const struct list_head *from,
                        const struct list_head *head, bool is_ahead);
struct list_head *steps(const struct list_head *from,
                        const struct list_head *head, bool is_ahead) {
  return from->next;
}
bool steps_then(const struct list_head *from, const struct list_head *head,
                bool is_ahead, const struct list_head *returned);
bool steps_then(const struct list_head *from, const struct list_head *head,
                bool is_ahead, const struct list_head *returned) {
  return (!is_ahead || returned != head) &&
         (unsigned long)returned >= PAGE_SIZE;
}
/* The request is in the list that is searched, and was not come to yet. */
struct ahead {
  bool is;
} ahead;
static __always_inline struct list_head *goes_on(const struct list_head *from,
                                                 const struct list_head *head) {
  struct list_head *next = steps(from, head, ahead.is);

  ahead.is &= next != &WATCHED->list;
  return next;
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
/* Only the header is copied to a variable of this name. */
#define COPIES(name, cs, val, size)                                  \
  ({                                                                 \
    int err_ = copies((cs)->req);                                    \
                                                                     \
    (void)ELSEWHERE;                                                 \
    if (!__builtin_strcmp(#val, "&oh")) gives_header((void *)(val)); \
    err_;                                                            \
  })
#define FINDS(name, fpq, unique) looks_for(unique)
#define ENDS(name, req) ends(req)
#define fuse_copy_finish(a) IF_CALLED(a, CHANGES)(fuse_copy_finish, a)
#define fuse_copy_one(a, ...) \
  IF_CALLED(a, COPIES)(fuse_copy_one, a, __VA_ARGS__)
#define fuse_copy_out_args(a, ...) \
  IF_CALLED(a, CHANGES)(fuse_copy_out_args, a, __VA_ARGS__)
#define fuse_notify(a, ...) IF_CALLED(a, CHANGES)(fuse_notify, a, __VA_ARGS__)
#define fuse_put_request(a) IF_CALLED(a, CHANGES)(fuse_put_request, a)
#define fuse_request_end(a) IF_CALLED(a, ENDS)(fuse_request_end, a)
#define fuse_request_find(a, ...) \
  IF_CALLED(a, FINDS)(fuse_request_find, a, __VA_ARGS__)
#define queue_interrupt(a) IF_CALLED(a, CHANGES)(queue_interrupt, a)
#define __fuse_get_request(a) IF_CALLED(a, CHANGES)(__fuse_get_request, a)
#undef clear_bit
#define clear_bit(bit, flags) ((void)(*(flags) &= ~(1ul << (bit))))
#define list_del_init(entry) ((void)ELSEWHERE)
#undef list_for_each_entry
#define list_for_each_entry(entry, head, member)                        \
  for (entry = list_entry(goes_on(head, head), typeof(*entry), member); \
       &entry->member != (head);                                        \
       entry =                                                          \
           list_entry(goes_on(&entry->member, head), typeof(*entry), member))
#define list_move(entry, head) ((void)ELSEWHERE)
#undef set_bit
#define set_bit(bit, flags) ((void)(*(flags) |= 1ul << (bit)))
#undef smp_load_acquire
#define smp_load_acquire(place) (*(place))
#undef spin_lock
#define spin_lock(lock) locks(lock)
#undef spin_unlock
#define spin_unlock(lock) ((void)ELSEWHERE)
#undef test_bit
#define test_bit(bit, flags) ((bool)(*(flags) >> (bit) & 1))

#include "dev.c"

/* What the claims about a write are given. Owed by the callers of
 * fuse_dev_do_write: the copy has no request yet, as fuse_copy_init leaves it.
 * Each is right for its type and no part of what the claims know.
 */
#define OF_WRITE struct fuse_dev *fud, struct fuse_copy_state *cs, size_t nbytes
bool begins(OF_WRITE);
bool begins(OF_WRITE) {
  return !cs->req & !seen.found & !seen.times & !seen.is_asked &
         ARE_APART(cs, &seen) & ARE_APART(fud, &seen) &
         ARE_APART(OWNER_OF(fud), &seen);
}

#define OF_ANSWER(name, holds)                                       \
  bool name(OF_WRITE);                                               \
  bool name(OF_WRITE) {                                              \
    ssize_t __maybe_unused err = fuse_dev_do_write(fud, cs, nbytes); \
                                                                     \
    return holds;                                                    \
  }
/* The request of the answer, found by its `unique`, was ended, and only once.
 */
#define IS_ENDED                                          \
  ((seen.found != NULL) & (seen.found_unique == UNIQUE) & \
   (seen.ended == seen.found) & (seen.times == 1))
/* No request had this `unique`, or there is no connection any more. */
#define IS_NONE \
  (!seen.found & !seen.times & ((seen.is_asked != 0) | (seen.is_over != 0)))

/* An answer that is taken has ended its request. */
OF_ANSWER(taken_answer_has_ended_its_request,
          err <= 0 || !IS_ANSWER || IS_ENDED)
/* One that is refused with ENOENT: its request is not in the table, or it was
 * ended by this answer. Owed by each that takes a request from the table of a
 * device: it ends that request.
 */
OF_ANSWER(answer_to_none_has_ended_it_or_finds_none,
          err != -ENOENT || !IS_ANSWER || IS_ENDED || IS_NONE)
/* Once it is found, it is ended, whatever is wrong with the answer. */
OF_ANSWER(answer_ends_what_it_finds, !IS_ANSWER || !seen.found || IS_ENDED)
/* Whatever is written, no request with another `unique` is ended. */
OF_ANSWER(answer_ends_no_other, !seen.times || IS_ENDED)

/* Each a little wrong, to see that the prover finds it. An INTERRUPT's answer
 * is taken, and a notification, and neither ends a request. An error says
 * neither that a request was ended nor that it was not.
 */
OF_ANSWER(taken_interrupt_has_ended_its_request,
          err <= 0 || !UNIQUE || IS_ENDED)
OF_ANSWER(taken_notification_has_ended_its_request,
          err <= 0 || (UNIQUE & FUSE_INT_REQ_BIT) || IS_ENDED)
OF_ANSWER(refused_answer_has_ended_its_request,
          err >= 0 || !IS_ANSWER || IS_ENDED)
OF_ANSWER(refused_answer_has_not_ended_its_request, err >= 0 || !seen.times)
OF_ANSWER(answer_to_none_has_ended_it, err != -ENOENT || !IS_ANSWER || IS_ENDED)
OF_ANSWER(answer_to_none_finds_none, err != -ENOENT || !IS_ANSWER || IS_NONE)

/* What is asked for is UNIQUE, in the search and in the claim about it. */
#define OF_SEARCH struct fuse_pqueue *fpq, u64 unique
bool asks_for_it(OF_SEARCH);
bool asks_for_it(OF_SEARCH) {
  return unique == UNIQUE && ARE_APART(fpq, &ahead);
}
/* The request is in the list that belongs to its `unique`, and that holds
 * still. Owed by the lock of the table, and by fuse_dev_do_read, which puts a
 * request there by fuse_req_hash, before the daemon has it.
 */
static __always_inline bool has_it(const struct list_head *head) {
  return WATCHED->in.h.unique == UNIQUE && &WATCHED->list != head &&
         ARE_APART(WATCHED, &ahead);
}
bool is_in_the_list(OF_SEARCH);
bool is_in_the_list(OF_SEARCH) {
  return asks_for_it(fpq, unique) && ahead.is &&
         has_it(&fpq->processing[fuse_req_hash(unique)]);
}
/* What holds at each turn of the search: always, and where the request is in
 * the list.
 */
#define OF_TURN const struct fuse_req *req, unsigned int hash, OF_SEARCH
bool searches(OF_TURN);
bool searches(OF_TURN) {
  return asks_for_it(fpq, unique) && (unsigned long)&req->list >= PAGE_SIZE;
}
bool has_it_ahead(OF_TURN);
bool has_it_ahead(OF_TURN) {
  return (ahead.is || req == WATCHED) && has_it(&fpq->processing[hash]) &&
         &req->list != &fpq->processing[hash];
}

/* It finds one with this `unique` if there is one. */
bool finds_one_that_is_there(OF_SEARCH);
bool finds_one_that_is_there(OF_SEARCH) {
  const struct fuse_req *req = (fuse_request_find)(fpq, unique);

  return req && req->in.h.unique == UNIQUE;
}
/* And never one that has another. */
bool finds_no_other(OF_SEARCH);
bool finds_no_other(OF_SEARCH) {
  const struct fuse_req *req = (fuse_request_find)(fpq, unique);

  return !req || req->in.h.unique == UNIQUE;
}
/* Each a little wrong, to see that the prover finds it. */
bool finds_none_that_is_there(OF_SEARCH);
bool finds_none_that_is_there(OF_SEARCH) {
  return !(fuse_request_find)(fpq, unique);
}
bool finds_always_one(OF_SEARCH);
bool finds_always_one(OF_SEARCH) { return (fuse_request_find)(fpq, unique); }

/* All that the proofs come to, to compare one kernel's with another's. */
bool every_claim(OF_WRITE, struct fuse_pqueue *fpq, struct fuse_req *req);
bool every_claim(OF_WRITE, struct fuse_pqueue *fpq, struct fuse_req *req) {
  return begins(fud, cs, nbytes) && copies_first(req) && copies_then(req, 0) &&
         finds_then(UNIQUE, req) &&
         taken_answer_has_ended_its_request(fud, cs, nbytes) &&
         answer_to_none_has_ended_it_or_finds_none(fud, cs, nbytes) &&
         answer_ends_what_it_finds(fud, cs, nbytes) &&
         answer_ends_no_other(fud, cs, nbytes) && is_in_the_list(fpq, UNIQUE) &&
         searches(req, 0, fpq, UNIQUE) && has_it_ahead(req, 0, fpq, UNIQUE) &&
         finds_one_that_is_there(fpq, UNIQUE) && finds_no_other(fpq, UNIQUE);
}

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether what is sent is answered, and may be interrupted (answers.h), of a
// small dev.c with the shapes of the kernels' own, and of one change of it at a
// time.
#include "kernel/extract/answers.h"

#include <memory>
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

namespace dcfs {
namespace {

using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::HasSubstr;
using ::testing::IsSupersetOf;
using ::testing::Not;

constexpr std::string_view kDev = R"(
# 1 "include/linux/kernel.h"
typedef unsigned long size_t;
int ask(void);
void *other_list(void);
void look(void *p);
extern int limit;
void done(int *n);
void *ERR_PTR(long error); long PTR_ERR(const void *ptr);
_Bool IS_ERR(const void *ptr);
enum { ___GFP_IO_BIT, ___GFP_ZERO_BIT };
void *kmem_cache_alloc_noprof(void *cache, unsigned flags);
struct list_head { struct list_head *next, *prev; };
void INIT_LIST_HEAD(struct list_head *list);
void list_add_tail(struct list_head *one, struct list_head *head);
void list_del_init(struct list_head *one);
_Bool list_empty(const struct list_head *head);
void set_bit(long nr, volatile unsigned long *addr);
_Bool test_and_set_bit(long nr, volatile unsigned long *addr);
_Bool test_and_clear_bit(long nr, volatile unsigned long *addr);
void change_bit(long nr, volatile unsigned long *addr);
void clear_bit(long nr, volatile unsigned long *addr);
void ___set_bit(unsigned long nr, volatile unsigned long *addr);
void generic___set_bit(unsigned long nr, volatile unsigned long *addr);
void ___clear_bit(unsigned long nr, volatile unsigned long *addr);
_Bool _test_bit(unsigned long nr, const volatile unsigned long *addr);
_Bool const_test_bit(unsigned long nr, const volatile unsigned long *addr);
#define bitop(op, nr, addr)                                      \
  ((__builtin_constant_p(nr) &&                                  \
    __builtin_constant_p((unsigned long)(addr) != 0UL) &&        \
    (unsigned long)(addr) != 0UL &&                              \
    __builtin_constant_p(*(const unsigned long *)(addr)))        \
       ? generic##op(nr, addr) : op(nr, addr))
#define __set_bit(nr, addr) bitop(___set_bit, nr, addr)
#define test_bit(nr, addr)                                       \
  (__builtin_constant_p(nr) ? const_test_bit(nr, addr) : _test_bit(nr, addr))
# 1 "fs/fuse/dev.c"
enum fuse_req_flag { FR_ISREPLY, FR_FORCE, FR_BACKGROUND, FR_PENDING, FR_SENT,
                     FR_INTERRUPTED };
struct fuse_args { unsigned opcode; _Bool force:1; _Bool noreply:1; };
struct fuse_req {
  struct list_head list; struct list_head intr_entry; struct fuse_args *args;
  unsigned long flags; int error; unsigned long unique;
};
struct fuse_pqueue { struct list_head *processing; };
struct fuse_iqueue;
struct fuse_iqueue_ops {
  void (*send_interrupt)(struct fuse_iqueue *fiq, struct fuse_req *req);
  void (*send_req)(struct fuse_iqueue *fiq, struct fuse_req *req);
};
struct fuse_iqueue {
  const struct fuse_iqueue_ops *ops; struct list_head pending, interrupts, bg;
  void *cache;
};
static struct fuse_req *fuse_request_alloc(struct fuse_iqueue *fiq,
                                           unsigned flags) {
  struct fuse_req *req = kmem_cache_alloc_noprof(
      fiq->cache, flags | (1U << ___GFP_ZERO_BIT));
  if (req) {
    INIT_LIST_HEAD(&req->list);
    __set_bit(FR_PENDING, &req->flags);
  }
  return req;
}
static struct fuse_req *fuse_get_req(struct fuse_iqueue *fiq) {
  struct fuse_req *req;
  int err = -4;
  if (ask()) goto out;
  req = fuse_request_alloc(fiq, 1U << ___GFP_IO_BIT);
  err = -12;
  if (!req) goto out;
  return req;
out:
  return ERR_PTR(err);
}
static void fuse_dev_queue_interrupt(struct fuse_iqueue *fiq,
                                     struct fuse_req *req) {
  if (list_empty(&req->intr_entry) && test_bit(FR_SENT, &req->flags))
    list_add_tail(&req->intr_entry, &fiq->interrupts);
}
static void fuse_dev_queue_req(struct fuse_iqueue *fiq, struct fuse_req *req) {
  list_add_tail(&req->list, &fiq->pending);
}
const struct fuse_iqueue_ops fuse_dev_fiq_ops = {
  .send_interrupt = fuse_dev_queue_interrupt, .send_req = fuse_dev_queue_req,
};
static void fuse_send_one(struct fuse_iqueue *fiq, struct fuse_req *req) {
  fiq->ops->send_req(fiq, req);
}
static int queue_interrupt(struct fuse_iqueue *fiq, struct fuse_req *req) {
  if (__builtin_expect(!test_bit(FR_INTERRUPTED, &req->flags), 0)) return -22;
  fiq->ops->send_interrupt(fiq, req);
  return 0;
}
static void request_wait_answer(struct fuse_iqueue *fiq, struct fuse_req *req) {
  if (!ask()) return;
  set_bit(FR_INTERRUPTED, &req->flags);
  if (test_bit(FR_SENT, &req->flags)) queue_interrupt(fiq, req);
}
static void __fuse_request_send(struct fuse_iqueue *fiq, struct fuse_req *req) {
  fuse_send_one(fiq, req);
  request_wait_answer(fiq, req);
}
static void fuse_args_to_req(struct fuse_req *req, struct fuse_args *args) {
  req->args = args;
}
long __fuse_simple_request(struct fuse_iqueue *fiq, struct fuse_args *args) {
  struct fuse_req *req;
  if (args->force) {
    req = fuse_request_alloc(fiq, 1U << ___GFP_IO_BIT);
    __set_bit(FR_FORCE, &req->flags);
  } else {
    req = fuse_get_req(fiq);
    if (IS_ERR(req)) return PTR_ERR(req);
  }
  fuse_args_to_req(req, args);
  if (!args->noreply)
    __set_bit(FR_ISREPLY, &req->flags);
  __fuse_request_send(fiq, req);
  return req->error;
}
static inline long fuse_simple_request(struct fuse_iqueue *fiq,
                                       struct fuse_args *args) {
  return __fuse_simple_request(fiq, args);
}
int fuse_simple_background(struct fuse_iqueue *fiq, struct fuse_args *args) {
  struct fuse_req *req = fuse_get_req(fiq);
  if (IS_ERR(req)) return PTR_ERR(req);
  fuse_args_to_req(req, args);
  __set_bit(FR_ISREPLY, &req->flags);
  list_add_tail(&req->list, &fiq->bg);
  return 0;
}
int fuse_simple_notify_reply(struct fuse_iqueue *fiq, struct fuse_args *args) {
  struct fuse_req *req = fuse_get_req(fiq);
  if (IS_ERR(req)) return PTR_ERR(req);
  ___clear_bit(FR_ISREPLY, &req->flags);
  fuse_args_to_req(req, args);
  fuse_send_one(fiq, req);
  return 0;
}
long fuse_dev_do_read(struct fuse_iqueue *fiq) {
  struct fuse_req *req = (struct fuse_req *)fiq->pending.next;
  clear_bit(FR_PENDING, &req->flags);
  if (ask() || !test_bit(FR_ISREPLY, &req->flags)) {
    look(req);
    return 0;
  }
  set_bit(FR_SENT, &req->flags);
  if (test_bit(FR_INTERRUPTED, &req->flags)) queue_interrupt(fiq, req);
  return 1;
}
)";

// A second way to the daemon, that waits for an answer to whatever it gives:
// dev_uring.c's.
constexpr std::string_view kRing = R"(
int fuse_uring_prepare_send(struct fuse_req *req) {
  if (ask()) return -5;
  set_bit(FR_SENT, &req->flags);
  return 0;
}
)";

constexpr std::string_view kNotDerived = "not derived";

std::string Sent(std::string_view via, std::string_view flags,
                 std::string_view then = "") {
  return absl::StrCat("k fs/fuse/a.c:f#1 derived | via=", via,
                      " | flags=", flags, " | compat=none", then, " | guard=-");
}

// The rows of `code` that WithAnswers adds to one of each send.
std::vector<std::string> RowsOf(std::string_view code) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(code, {"-std=gnu11"}, "fs/fuse/dev.c");
  EXPECT_TRUE(unit.ok()) << unit.status();
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  return WithAnswers("k", contexts, "",
                     {Sent("fuse_simple_request", "noreply:0"),
                      Sent("fuse_simple_request", "noreply:1"),
                      Sent("fuse_simple_background", "noreply:0"),
                      Sent("fuse_simple_notify_reply", "noreply:0")});
}

// kDev with each of `changes`, which are there.
std::string With(
    const std::vector<std::pair<std::string_view, std::string_view>> &changes) {
  std::string code(kDev);
  for (const auto &[was, is] : changes) {
    EXPECT_THAT(code, HasSubstr(was));
    code = absl::StrReplaceAll(code, {{was, is}});
  }
  return code;
}

TEST(AnswersTest, EachSendSaysWhetherItIsAnsweredAndInterrupted) {
  EXPECT_THAT(
      RowsOf(kDev),
      ElementsAre(
          Sent("fuse_simple_request", "noreply:0",
               " | reply=yes | interrupt=may"),
          Sent("fuse_simple_request", "noreply:1",
               " | reply=no | interrupt=no"),
          Sent("fuse_simple_background", "noreply:0",
               " | reply=yes | interrupt=no"),
          Sent("fuse_simple_notify_reply", "noreply:0",
               " | reply=no | interrupt=no"),
          "k awaits fs/fuse/dev.c:fuse_dev_do_read | reply=yes",
          "k interrupts fs/fuse/dev.c:fuse_dev_queue_interrupt | awaited | "
          "waited for in fs/fuse/dev.c:request_wait_answer"));
}

// What waits for an answer to all it gives makes an INTERRUPT possible for a
// request that has none.
TEST(AnswersTest, ARingAwaitsWhatHasNoReply) {
  EXPECT_THAT(
      RowsOf(absl::StrCat(kDev, kRing)),
      IsSupersetOf(
          {Sent("fuse_simple_request", "noreply:1",
                " | reply=no | interrupt=may"),
           Sent("fuse_simple_background", "noreply:0",
                " | reply=yes | interrupt=no"),
           Sent("fuse_simple_notify_reply", "noreply:0",
                " | reply=no | interrupt=no"),
           std::string("k awaits fs/fuse/dev.c:fuse_uring_prepare_send | "
                       "reply=yes,no")}));
}

// Rows of what is no send by a function, or may be any.
TEST(AnswersTest, ARowThatIsNoRequestAwaitsNothing) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(kDev, {"-std=gnu11"}, "fs/fuse/dev.c");
  ASSERT_TRUE(unit.ok()) << unit.status();
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  std::string by_hand =
      absl::StrCat(Sent("fuse_copy_one", "noreply:1"), " | header=len");
  std::vector<std::string> rows = WithAnswers(
      "k", contexts, "",
      {by_hand, Sent("fuse_simple_request", "any"),
       Sent("fuse_simple_other", "noreply:0"), "k op 1 FUSE_LOOKUP | x"});
  EXPECT_THAT(rows,
              IsSupersetOf({absl::StrCat(Sent("fuse_copy_one", "noreply:1",
                                              " | reply=no | interrupt=no"),
                                         " | header=len"),
                            Sent("fuse_simple_request", "any",
                                 " | reply=may | interrupt=may"),
                            Sent("fuse_simple_other", "noreply:0",
                                 " | reply=may | interrupt=may"),
                            std::string("k op 1 FUSE_LOOKUP | x")}));
}

// One change that a kernel could make, and what it makes of one row.
TEST(AnswersTest, AChangeOfTheKernelChangesTheRow) {
  for (const auto &[was, is, row] :
       std::vector<std::tuple<std::string_view, std::string_view, std::string>>{
           // A send that sets the bit of another, or does not.
           {"if (!args->noreply)\n", "if (ask())\n",
            Sent("fuse_simple_request", "noreply:0",
                 " | reply=may | interrupt=may")},
           {"if (!args->noreply)\n", "",
            Sent("fuse_simple_request", "noreply:1",
                 " | reply=yes | interrupt=may")},
           {"  ___clear_bit(FR_ISREPLY, &req->flags);",
            "  __set_bit(FR_ISREPLY, &req->flags);",
            Sent("fuse_simple_notify_reply", "noreply:0",
                 " | reply=yes | interrupt=no")},
           // Memory that is not 0 has any bit.
           {"flags | (1U << ___GFP_ZERO_BIT)", "flags",
            Sent("fuse_simple_request", "noreply:1",
                 " | reply=may | interrupt=may")},
           {"flags | (1U << ___GFP_ZERO_BIT)",
            "flags & ~(1U << ___GFP_ZERO_BIT)",
            Sent("fuse_simple_background", "noreply:0",
                 " | reply=yes | interrupt=may")},
           // A read that waits for what has no answer.
           {"ask() || !test_bit(FR_ISREPLY, &req->flags)", "ask()",
            Sent("fuse_simple_request", "noreply:1",
                 " | reply=no | interrupt=may")},
           // Who waits for a request that is sent in the background.
           {"list_add_tail(&req->list, &fiq->bg);",
            "list_add_tail(&req->list, &fiq->bg);"
            " if (ask()) request_wait_answer(fiq, req);",
            Sent("fuse_simple_background", "noreply:0",
                 " | reply=yes | interrupt=may")},
           // One that is interrupted before it is sent.
           {"list_add_tail(&req->list, &fiq->bg);",
            "set_bit(FR_INTERRUPTED, &req->flags);"
            " list_add_tail(&req->list, &fiq->bg);",
            Sent("fuse_simple_background", "noreply:0",
                 " | reply=yes | interrupt=may")}}) {
    EXPECT_THAT(RowsOf(With({{was, is}})),
                AllOf(Contains(row), Not(Contains(HasSubstr(kNotDerived)))))
        << was << " -> " << is;
  }
}

// What a send does beside, and the other functions of a bit.
TEST(AnswersTest, WhatChangesNoFlagChangesNoRow) {
  constexpr std::string_view kReply =
      "  ___clear_bit(FR_ISREPLY, &req->flags);";
  std::vector<std::string> rows = RowsOf(kDev);
  for (std::string_view is :
       {"  { int n __attribute__((cleanup(done))) = limit; int at[2];"
        " at[ask()] = n; asm volatile(\"\" : : \"r\"(n)); }"
        " ___clear_bit(FR_ISREPLY, &req->flags);",
        "  if (test_and_set_bit(FR_ISREPLY, &req->flags)) look(req);"
        " test_and_clear_bit(FR_ISREPLY, &req->flags);",
        "  if (test_and_set_bit(FR_ISREPLY, &req->flags))"
        " list_add_tail(&req->list, &fiq->bg);"
        " clear_bit(FR_ISREPLY, &req->flags);"}) {
    EXPECT_THAT(RowsOf(With({{kReply, is}})), ElementsAreArray(rows)) << is;
  }
}

constexpr std::string_view kAsksForSent = " && test_bit(FR_SENT, &req->flags)";

std::string Without(std::string_view code, std::string_view part,
                    std::string_view with = "") {
  std::string changed(code);
  EXPECT_EQ(absl::StrReplaceAll({{part, with}}, &changed), 1) << part;
  return changed;
}

// v6.14's to v7.1's, but for v6.18's, which leaves that to who calls.
TEST(AnswersTest, WhoCallsMayAskWhetherADaemonWasGivenIt) {
  std::string code = Without(kDev, kAsksForSent);
  EXPECT_THAT(RowsOf(code), Not(Contains(HasSubstr(kNotDerived))));
  EXPECT_THAT(
      RowsOf(
          Without(code, "if (test_bit(FR_SENT, &req->flags)) queue", "queue")),
      Contains(HasSubstr("fuse_simple_request not derived: whether a request "
                         "is answered: it interrupts what no daemon was "
                         "given")));
  EXPECT_THAT(
      RowsOf(absl::StrCat(Without(code, "  set_bit(FR_SENT, &req->flags);\n"),
                          kRing)),
      Contains(HasSubstr("fuse_dev_do_read not derived: whether a request is "
                         "answered: it interrupts what no daemon was given")));
}

// Its answer to an INTERRUPT may ask for another, of a request it was given.
TEST(AnswersTest, WhatADaemonWasGivenIsFoundInItsList) {
  constexpr std::string_view kWrite = R"(
static struct fuse_req *fuse_request_find(struct fuse_pqueue *fpq,
                                          unsigned long unique) {
  struct fuse_req *req;
  for (req = ({ void *at = (void *)(&fpq->processing[unique % 256])->next;
                (struct fuse_req *)(at - __builtin_offsetof(struct fuse_req,
                                                            list)); });
       &req->list != &fpq->processing[unique % 256];
       req = ({ void *at = (void *)req->list.next;
                (struct fuse_req *)(at - __builtin_offsetof(struct fuse_req,
                                                            list)); })) {
    if (req->unique == unique) return req;
  }
  return (void *)0;
}
long fuse_dev_do_write(struct fuse_iqueue *fiq, struct fuse_pqueue *fpq) {
  struct fuse_req *req = fuse_request_find(fpq, ask());
  if (!req) return -2;
  return queue_interrupt(fiq, req);
}
void fuse_ring_give(struct fuse_pqueue *fpq, struct fuse_req *req) {
  list_add_tail(&req->list, &fpq->processing[req->unique % 256]);
}
)";
  std::string code = absl::StrCat(Without(kDev, kAsksForSent), kWrite);
  std::vector<std::string> rows = RowsOf(code);
  EXPECT_THAT(rows, Not(Contains(HasSubstr(kNotDerived))));
  EXPECT_THAT(rows, Contains("k awaits fs/fuse/dev.c:fuse_ring_give | "
                             "reply=yes,no"));
  // One from another list is not known to be.
  EXPECT_THAT(
      RowsOf(Without(code, "(void *)(&fpq->processing[unique % 256])->next",
                     "(void *)((struct list_head *)other_list())->next")),
      Contains(HasSubstr("fuse_dev_do_write not derived: whether a request is "
                         "answered: it interrupts what no daemon was given")));
}

// What is not as it is followed makes each send one that may be answered and
// interrupted, and says why.
TEST(AnswersTest, WhatIsNotFollowedIsSaidAndMayBeAnything) {
  for (const auto &[was, is, why] :
       std::vector<std::tuple<std::string_view, std::string_view, std::string>>{
           {"req->args = args;", "req->args = args; req->flags |= 1;",
            "it uses the flags as is not followed"},
           {"req->args = args;",
            "req->args = args; set_bit(ask(), &req->flags);",
            "it uses the flags as is not followed"},
           {"req->args = args;",
            "req->args = args; change_bit(FR_FORCE, &req->flags);",
            "it uses the flags as is not followed"},
           {"req->args = args;", "req->args = args; look(&req->flags);",
            "it uses the flags as is not followed"},
           {"req->args = args;", "req->args = args; args->noreply = 0;",
            "it changes noreply"},
           {"req->args = args;",
            "req->args = args; if (ask()) fuse_args_to_req(req, args);"
            " set_bit(FR_ISREPLY, &req->flags);",
            "which calls it"},
           {"if (__builtin_expect(!test_bit(FR_INTERRUPTED, &req->flags), 0)) "
            "return -22;",
            "", "it interrupts one whose sender was not"},
           {"  fiq->ops->send_interrupt(fiq, req);\n  return 0;",
            "  fuse_dev_queue_interrupt(fiq, req);\n  return 0;", ""},
           {"static void fuse_send_one(",
            "void (*other)(struct fuse_iqueue *, struct fuse_req *) = "
            "fuse_dev_queue_interrupt;\nstatic void fuse_send_one(",
            "it is not only called, or by send_interrupt"},
           {"static void fuse_send_one(",
            "struct other { void (*it)(struct fuse_iqueue *, struct fuse_req "
            "*); } other = { .it = fuse_dev_queue_interrupt };\n"
            "static void fuse_send_one(",
            "it is not only called, or by send_interrupt"},
           {"static void __fuse_request_send(",
            "void *waits(void) { return request_wait_answer; }\n"
            "static void __fuse_request_send(",
            "is not only called by name"},
           {"req->args = args;",
            "req->args = args; struct list_head *to = (void *)args;"
            " list_add_tail(&req->list, to);",
            "it puts a request in a list that `to` has"},
           {"  request_wait_answer(fiq, req);\n",
            "  request_wait_answer(fiq, (struct fuse_req *)fiq->bg.next);\n",
            "a request that is in no variable"},
           {"  set_bit(FR_INTERRUPTED, &req->flags);\n",
            "  set_bit(FR_INTERRUPTED, &((struct fuse_req *)fiq->bg.next)"
            "->flags);\n",
            "it interrupts one that is in no variable"},
           // One that takes the requests of others from a list.
           {"static void fuse_args_to_req(",
            "void fuse_interrupt_all(struct fuse_iqueue *fiq) {\n"
            "  struct fuse_req *req = (struct fuse_req *)fiq->bg.next;\n"
            "  set_bit(FR_INTERRUPTED, &req->flags);\n"
            "  if (test_bit(FR_SENT, &req->flags)) queue_interrupt(fiq, req);\n"
            "}\nstatic void fuse_args_to_req(",
            "it interrupts one that it did not make"},
           {"  clear_bit(FR_PENDING, &req->flags);",
            "  clear_bit(FR_ISREPLY, &req->flags);",
            "it says of the answer of one that it did not make"},
           {"static void fuse_args_to_req(",
            "void fuse_give(struct fuse_iqueue *fiq, struct fuse_args *args) {"
            " ((struct fuse_req *)fiq->bg.next)->args = args; }\n"
            "static void fuse_args_to_req(",
            "it gives arguments to one that is in no variable"},
           {"list_add_tail(&req->intr_entry, &fiq->interrupts);", "look(req);",
            "nothing is found that sends an INTERRUPT"},
           {"set_bit(FR_SENT, &req->flags);", "",
            "its flags are not as they were known"}}) {
    std::vector<std::string> rows = RowsOf(With({{was, is}}));
    if (why.empty()) {
      EXPECT_THAT(rows, Not(Contains(HasSubstr(kNotDerived)))) << is;
      continue;
    }
    EXPECT_THAT(rows, Contains(AllOf(HasSubstr(kNotDerived), HasSubstr(why))))
        << was << " -> " << is;
    EXPECT_THAT(rows, Contains(Sent("fuse_simple_background", "noreply:0",
                                    " | reply=may | interrupt=may")))
        << was << " -> " << is;
  }
}

}  // namespace
}  // namespace dcfs

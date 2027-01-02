// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether who sends a request and waits does so until no server can get it
// (waited_sends.h), on small functions with the shapes of fs/fuse/dev.c's, and
// on one change of them at a time.
// No proof: what Clang makes of C has no model to prove against. None tried.
#include "kernel/extract/waited_sends.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/btree_set.h"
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

using ::testing::Contains;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

// The wait is as include/linux/wait.h has it.
constexpr std::string_view kDev = R"(
enum { FR_FORCE, FR_PENDING, FR_SENT, FR_FINISHED, FR_URING };
struct list_head { struct list_head *next, *prev; };
struct fuse_args { int opcode; _Bool abort_on_kill : 1; };
struct fuse_file { int fh; };
struct fuse_req { struct list_head list, intr; struct fuse_args *args;
                  unsigned long flags; int error; int waitq; };
_Bool _test_bit(unsigned nr, const unsigned long *at);
_Bool const_test_bit(unsigned nr, const unsigned long *at);
void set_bit(unsigned nr, unsigned long *at);
long prepare_to_wait_event(int *wq, int *entry, int state);
void finish_wait(int *wq, int *entry), schedule(void);
void list_del(struct list_head *entry);
void lock(int *at), fuse_abort_conn(void), fuse_send_one(struct fuse_req *req);
int ask(void);
extern unsigned long other_flags;
extern unsigned any_flag;
extern void (*hook)(void);
void unlock(int *at);
_Bool fuse_uring_remove_pending_req(struct fuse_req *req);
#define test_bit(nr, at) ((__builtin_constant_p(nr) && \
    __builtin_constant_p(*(const unsigned long *)(at))) ? \
    const_test_bit(nr, at) : _test_bit(nr, at))
#define wait(wq, condition, state) ({ __label__ out; int entry; long ret = 0; \
    for (;;) { \
      long got = prepare_to_wait_event(&wq, &entry, state); \
      if (condition) break; \
      if ((!__builtin_constant_p(state) || (state & 257)) && got) { \
        ret = got; goto out; \
      } \
      schedule(); \
    } \
    finish_wait(&wq, &entry); \
out: ret; })
#define wait_event(wq, condition, state) ({ int err = 0; \
    if (!(condition)) err = wait(wq, condition, state); err; })
int handle_of(struct fuse_file *ff) { return ff->fh; }
_Bool fuse_remove_pending_req(struct fuse_req *req, int *held) {
  int locked __attribute__((cleanup(unlock))) = 1;
  lock(held);
  if (test_bit(FR_PENDING, &req->flags)) {
    list_del(&req->list);
    req->error = -4;
    return 1;
  }
  return 0;
}
_Bool fuse_uring_remove_pending_req(struct fuse_req *req) {
  return fuse_remove_pending_req(req, (int *)0);
}
static void note(void) { hook(); }
static void request_wait_answer(struct fuse_req *req) {
  int seen[2];
  int err = wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 1);
  if (!err) return;
  set_bit(2, &req->flags);
  seen[ask()] = 1;
  hook();
  note();
  if (!test_bit(FR_FORCE, &req->flags)) {
    _Bool removed;
    err = wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 258);
    if (__builtin_expect(!err, 1)) return;
    if (req->args->abort_on_kill) {
      fuse_abort_conn();
      return;
    }
    if (test_bit(FR_URING, &req->flags))
      removed = fuse_uring_remove_pending_req(req);
    else
      removed = fuse_remove_pending_req(req, (int *)0);
    if (removed) return;
  }
  wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 2);
}
static void __fuse_request_send(struct fuse_req *req) {
  fuse_send_one(req);
  request_wait_answer(req);
  asm volatile("" : : : "memory");
  if (test_bit(FR_PENDING, &req->flags)) ask();
}
static void flush_bg_queue(struct fuse_req **next) { fuse_send_one(*next); }
struct fuse_req *fuse_get_req(struct fuse_args *args);
int fuse_simple_request(struct fuse_args *args) {
  struct fuse_req *req = fuse_get_req(args);
  struct list_head list = {};
  __fuse_request_send(req);
  flush_bg_queue(&req);
  return req->error;
}
int fuse_send_init(int flags) {
  struct fuse_args args = {.opcode = 26};
  args.abort_on_kill = 1;
  return fuse_simple_request(&args);
}
)";

absl::btree_set<std::string> NotWaited(std::string_view dev) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit = ParseUnit(
      dev, {"-std=gnu11", "--target=x86_64-linux-gnu"}, "/src/fs/fuse/dev.c");
  if (!unit.ok()) {
    return {unit.status().ToString()};
  }
  std::vector<clang::ASTContext *> units = {&(*unit)->getASTContext()};
  return NotWaitedFor(FuseProgram(units, "/src", FuseProgram::kFuseFiles,
                                  /*known=*/std::nullopt));
}

// kDev with its one `from` made `to`.
std::string With(std::string_view from, std::string_view to) {
  std::string changed(kDev);
  EXPECT_EQ(absl::StrReplaceAll({{from, to}}, &changed), 1) << from;
  return changed;
}

TEST(WaitedSendsTest, WhoWaitsDoesSoToTheEnd) {
  EXPECT_THAT(NotWaited(kDev), IsEmpty());
  // As before Linux 7.1.
  EXPECT_THAT(NotWaited(With("      fuse_abort_conn();\n      return;\n", "")),
              IsEmpty());
  // Another list of the request is none to send it from.
  EXPECT_THAT(
      NotWaited(With(
          "int fuse_simple_request(struct fuse_args *args) {\n",
          "void list_add_tail(struct list_head *entry, struct list_head *to);\n"
          "static void notes(struct fuse_req *req, struct list_head *to) {\n"
          "  list_add_tail(&req->intr, to);\n"
          "}\n"
          "int fuse_simple_request(struct fuse_args *args) {\n"
          "  if (ask()) notes(fuse_get_req(args), 0);\n")),
      IsEmpty());
  // As before abort_on_kill was there.
  EXPECT_THAT(NotWaited(absl::StrReplaceAll(
                  kDev, {{" _Bool abort_on_kill : 1;", ""},
                         {"  args.abort_on_kill = 1;\n", ""},
                         {"    if (req->args->abort_on_kill) {\n"
                          "      fuse_abort_conn();\n      return;\n    }\n",
                          ""}})),
              IsEmpty());
}

TEST(WaitedSendsTest, WhoGoesOnBeforeTheRequestEndedIsRefused) {
  constexpr std::string_view kEarly =
      "__fuse_request_send: it may end before the request it sent did";
  constexpr std::string_view kAborts = "which may have a handle";
  constexpr std::string_view kBeside =
      "it sends a request that fuse_simple_request is given";
  for (
      const auto &[from, to, why] : std::vector<
          std::tuple<std::string_view, std::string_view, std::string_view>>{
          // A signal ends the wait, and the request is still on its list.
          {"  if (!err) return;\n", "  return;\n", kEarly},
          {"    if (removed) return;\n", "    return;\n", kEarly},
          {"  return 0;\n}\n_Bool fuse_uring",
           "  return 1;\n}\n_Bool fuse_uring", kEarly},
          {"    list_del(&req->list);\n", "", kEarly},
          {"    list_del(&req->list);\n", "    list_del(&req->intr);\n",
           kEarly},
          {"  if (test_bit(FR_PENDING, &req->flags)) {\n", "  if (ask()) {\n",
           kEarly},
          // Somebody may have read it meanwhile.
          {"    list_del(&req->list);\n",
           "    unlock(held); lock(held); list_del(&req->list);\n", kEarly},
          {"    list_del(&req->list);\n",
           "    asm volatile(\"\"); list_del(&req->list);\n", kEarly},
          {"    list_del(&req->list);\n",
           "    prepare_to_wait_event(held, held, 1); list_del(&req->list);\n",
           kEarly},
          {"  if (test_bit(FR_PENDING, &req->flags)) {\n",
           "  if (test_bit(FR_SENT, &req->flags)) {\n", kEarly},
          {"  wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 2);\n",
           "", kEarly},
          {"  wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 2);\n",
           "  wait_event(req->waitq, test_bit(FR_SENT, &req->flags), 2);\n",
           kEarly},
          {"  wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 2);\n",
           "  wait_event(req->waitq, test_bit(FR_FINISHED, &other_flags), "
           "2);\n",
           kEarly},
          {"  wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 2);\n",
           "  wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 1);\n",
           kEarly},
          {"  wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 2);\n",
           "  wait_event(req->waitq, test_bit(FR_FINISHED, (unsigned long "
           "*)seen), 2);\n",
           kEarly},
          {"  wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 2);\n",
           "  wait_event(req->waitq, test_bit(any_flag, &req->flags), 2);\n",
           kEarly},
          {"  wait_event(req->waitq, test_bit(FR_FINISHED, &req->flags), 2);\n",
           "  wait_event(req->waitq, test_bit(ask(), &req->flags), 2);\n",
           kEarly},
          {"    req->error = -4;\n",
           "    return fuse_uring_remove_pending_req(req);\n",
           "it calls fuse_remove_pending_req"},
          {"    if (req->args->abort_on_kill) {\n", "    if (ask()) {\n",
           kEarly},
          {"  request_wait_answer(req);\n", "", kEarly},
          // What is not waited for may have a handle.
          {"  args.abort_on_kill = 1;\n",
           "  args.abort_on_kill = 1;\n"
           "  args.opcode = handle_of((void *)0);\n",
           kAborts},
          {"{.opcode = 26};\n  args.abort_on_kill = 1;\n",
           "{.opcode = handle_of((void *)0), .abort_on_kill = 1};\n", kAborts},
          {"int fuse_send_init(int flags) {\n  struct fuse_args args = "
           "{.opcode = "
           "26};\n",
           "int fuse_send_init(struct fuse_args *all) {\n"
           "  struct fuse_args args = {.opcode = 26};\n",
           kAborts},
          // It is sent beside that.
          {"  __fuse_request_send(req);\n", "  fuse_send_one(req);\n", kBeside},
          {"  __fuse_request_send(req);\n", "",
           "fuse_simple_request: it does not wait for what it sends"},
          {"int fuse_simple_request(struct fuse_args *args) {\n",
           "static void beside(struct fuse_req *req) { fuse_send_one(req); }\n"
           "int fuse_simple_request(struct fuse_args *args) {\n"
           "  if (ask()) { beside(fuse_get_req(args)); return 0; }\n",
           kBeside},
          {"int fuse_simple_request(struct fuse_args *args) {\n",
           "void list_add_tail(struct list_head *entry, struct list_head "
           "*to);\n"
           "static void later(struct fuse_req *req, struct list_head *to) {\n"
           "  list_add_tail(&req->list, to);\n"
           "}\n"
           "int fuse_simple_request(struct fuse_args *args) {\n"
           "  if (ask()) { later(fuse_get_req(args), 0); return 0; }\n",
           kBeside},
          {"  request_wait_answer(req);\n  asm",
           "  request_wait_answer(0);\n  asm", kEarly},
      }) {
    EXPECT_THAT(NotWaited(With(from, to)), Contains(HasSubstr(why)))
        << from << " -> " << to;
  }
}

// Of a kernel with other names nothing is known.
TEST(WaitedSendsTest, WhatIsNotReadIsRefused) {
  for (std::string_view name : {"__fuse_request_send", "fuse_simple_request"}) {
    std::vector<std::pair<std::string_view, std::string_view>> renamed = {
        {name, "fuse_sends"}};
    EXPECT_THAT(NotWaited(absl::StrReplaceAll(kDev, renamed)),
                Contains(absl::StrCat(name, " is not read")));
  }
  for (const std::string &other :
       {absl::StrReplaceAll(
            kDev, {{"req->flags", "req->bits"}, {"long flags;", "long bits;"}}),
        absl::StrReplaceAll(kDev, {{"req->list", "req->entry"},
                                   {"list, intr;", "entry, intr;"}})}) {
    EXPECT_THAT(NotWaited(other),
                Contains(HasSubstr("a request has no flags, or no list")));
  }
  // With no handle there is nothing to ask.
  EXPECT_THAT(NotWaited("void more(void) {}"), IsEmpty());
}

}  // namespace
}  // namespace dcfs

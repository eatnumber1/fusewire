// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which forms of C are refused as no pass sees what they do (unseen_forms.h),
// each in a function of its own, beside what the kernels do that is like it.
// No proof: what Clang makes of C has no model to prove against. None tried.
#include "kernel/extract/unseen_forms.h"

#include <array>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "bedrock/testonly/files.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "fusewire/testonly/test_arguments.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/row_gaps.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::testing::AllOf;
using ::testing::AnyOf;
using ::testing::AnyOfArray;
using ::testing::Contains;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::StartsWith;

// smp_load_acquire is as arm64 has it.
constexpr std::string_view kTypes = R"(
# 1 "/src/include/linux/refcount.h"
typedef struct { int refs; } refcount_t;
void refcount_set(refcount_t *r, int n);
# 1 "/src/include/linux/other.h"
typedef unsigned long size_t;
struct address_space { struct inode *host; unsigned order; };
struct inode { unsigned number; };
struct pipe_buffer { unsigned offset, len; };
struct folio { unsigned long flags; };
void set_delayed_call(void *call, void (*fn)(void *), void *arg);
struct kiocb { struct file *ki_filp; long ki_pos; };
struct list_head { struct list_head *next, *prev; };
struct file { unsigned f_mode; void *private_data; };
struct iovec { void *base; size_t len; };
void *memset(void *p, int c, size_t n), *memcpy(void *to, const void *from, size_t n);
void prints(const char *how, ...), looks(const unsigned *at), changes(unsigned *at), takes(int n);
unsigned long copy_from_user(void *to, const void *from, size_t n);
unsigned *gives_back(const unsigned *at);
unsigned long gives_number(const unsigned *at);
struct iovec gives_within(const unsigned *at);
int ends_at(const unsigned *at, unsigned **end), ends_in(const unsigned *at, void *end);
int ends_as(const unsigned *at, unsigned long *end);
int compares(const unsigned *at, const void *to, unsigned *less);
void __free_kfree(void *at), frees(void *at);
void cleans(unsigned **at);
int idr_alloc_cyclic(void *kept), finds(void *given, ...);
void fput(struct file *file), old();
void kmem_cache_free(void *p), kmem_cache_shrink(void *p), kvfree_call_rcu(void *head, void *p);
void copy_to_user(void *to, const void *from, size_t n), puts_to_user(void *to);
void iomap_file_buffered_write(void *kept), sort(void *all, size_t n);
void set_bit(long nr, unsigned long *at), counts(unsigned long at);
_Bool test_bit(long nr, const unsigned long *at);
_Bool test_and_set_bit(long nr, unsigned long *at);
#define __smp_load_acquire(p) ({ \
  union { typeof(*p) __val; char __c[1]; } __u; typeof(p) __p = (p); \
  asm("ldar %0, %1" : "=r"(*(typeof(*p) *)__u.__c) : "m"(*__p) : "memory"); \
  __u.__val; })
#define smp_load_acquire(p) __smp_load_acquire(p)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define IN_MEMORY(at) asm("" : : "m"(at))
#define SETS_BIT(to, at) asm("btsl $1,%1" : "=r"(to) : "m"(at))
#define smp_store_release(p, v) ({ typeof(p) __p = (p); looks(__p); \
  asm("stlr %1, %0" : "=Q"(*__p) : "r"(v)); })
#define xchg(p, v) ({ typeof(p) __ai_ptr = (p); __ai_ptr; })
#define READ_ONCE(x) (sizeof(x), *(const volatile typeof(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile typeof(x) *)&(x) = (v))
#define HOOKED(...) ({ void (*it_func)(int) = takes; it_func(1); })
# 1 "/src/include/uapi/linux/fuse.h"
struct fuse_forget_in { unsigned nlookup; };
struct fuse_forget_one { unsigned nodeid, nlookup; };
struct fuse_in_header { unsigned len; };
struct fuse_poll_in { unsigned fh, kh; };
struct fuse_release_in { unsigned fh, flags; };
# 1 "/src/fs/fuse/fuse_i.h"
struct fuse_iqueue_ops { void (*send)(int); };
struct fuse_args { int opcode; _Bool out_pages, page_zeroing; void (*end)(struct fuse_args *);
                   struct fuse_iqueue_ops ops; };
struct fuse_conn { unsigned minor, no_access; refcount_t count; struct inode *root;
                   const struct fuse_iqueue_ops *ops; struct { unsigned most; } limits;
                   struct iovec vec; int users[2]; unsigned long state;
                   unsigned congestion_threshold; };
struct fuse_req { unsigned long flags; };
struct fuse_dev { struct fuse_conn *fc; };
struct fuse_folio_desc { unsigned length; };
struct fuse_args_pages { struct fuse_args args; struct { unsigned n; }; };
struct fuse_hooks { void (*all[2])(int); };
struct fuse_iext { unsigned start, end; void *backing; unsigned backing_offset; };
struct fuse_backing { int count; };
struct fuse_makers { struct fuse_conn (*made)(void); void (*fill)(void *), (*ends)(struct fuse_conn *); };
struct fuse_copy_state { _Bool write, skip_folio_copy; struct fuse_conn *fc; };
void sneaks(const unsigned *at) { *(unsigned *)at = 1; }
void hands_on(const unsigned *at) { looks(at); }
void keeps(const unsigned *at) { const unsigned *to = at; }
void asks(const unsigned *at) { takes(!at); }
#define LATER(p) ({ typeof(p) at = (p); *at; })
# 1 "/src/fs/fuse/dir.c"
)";

std::vector<std::string> RowsOf(std::string_view code) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit = ParseUnit(
      absl::StrCat(kTypes, code), {"-std=gnu11", "--target=x86_64-linux-gnu"},
      "/src/fs/fuse/dir.c");
  if (!unit.ok()) {
    return {unit.status().ToString()};
  }
  std::vector<clang::ASTContext *> units = {&(*unit)->getASTContext()};
  return UnseenForms("k", units, "/src");
}

// No proof: what Clang makes of C has no model to prove against. None tried.
TEST(UnseenFormsTest, AFormThatNoPassSeesIsRefused) {
  std::string call =
      "is a call by a pointer that is in no field, or in a variable";
  auto address = [](std::string_view field) {
    return absl::StrCat("is the address of ", field,
                        ", and goes where a store to it has no name");
  };
  std::string stored =
      "is a call of what a function stored in fuse_iqueue_ops.send";
  auto unread = [](std::string_view field) {
    return absl::StrCat("is fuse_conn.", field,
                        ", and is neither loaded nor stored by its name");
  };
  std::string minor = address("fuse_conn.minor");
  std::string threshold = address("fuse_conn.congestion_threshold");
  std::string fills = "fills a struct at once";
  std::string clears = "clears a struct that may be in use";
  std::string handed = "hands out a struct as a `void *`";
  std::string copies = "copies a struct at once";
  std::string assembled = "is given to assembly, which may store anywhere in it";
  std::string bytes = "copies or fills a struct by its bytes";
  for (const auto &[code, form, why] :
       std::vector<std::tuple<std::string_view, std::string_view, std::string>>{
           {"void (*fn)(int) = takes; fn(1);", "fn(1)", call},
           {"void (*fn)(int) = takes; (*fn)(1);", "(*fn)(1)", call},
           {"struct fuse_iqueue_ops ops = {0}; ops.send = takes; ops.send(1);",
            "ops.send(1)", call},
           {"struct { struct fuse_iqueue_ops ops; } next = {{0}};"
            "next.ops.send = takes; next.ops.send(1);",
            "next.ops.send(1)", call},
           {"struct fuse_iqueue_ops ops = {0}, *p = &ops; p->send = takes;"
            "p->send(1);",
            "p->send(1)", stored},
           {"struct fuse_iqueue_ops ops = {0}; ops.send = takes;"
            "(&ops)->send(1);",
            "(&ops)->send(1)", stored},
           {"struct fuse_iqueue_ops ops[1] = {{0}}; ops[0].send = takes;"
            "ops[0].send(1);",
            "ops[0].send(1)", stored},
           {"static struct fuse_iqueue_ops ops; ops.send = takes; ops.send(1);",
            "ops.send(1)", stored},
           {"struct fuse_iqueue_ops ops = {.send = takes}, *p = &ops;"
            "(*p->send)(1);",
            "(*p->send)(1)", stored},
           {"struct { void (*send)(int); } ops = {0}, *p = &ops;"
            "p->send = takes; p->send(1);",
            "p->send(1)", "is a call of what a function stored in .send"},
           {"struct { struct fuse_iqueue_ops ops; } o = {takes}, *p = &o;"
            "p->ops.send(1);",
            "p->ops.send(1)", stored},
           {"extern struct fuse_hooks *hooks; hooks->all[1] = takes;"
            "hooks->all[1](1);",
            "hooks->all[1](1)", call},
           {"unsigned *at = &fc->minor; *at = 1;", "&fc->minor", minor},
           {"int *at = &fc->users[1]; *at = 1;", "&fc->users[1]",
            address("fuse_conn.users")},
           {R"(asm("" : "=m"(fc->minor));)", "fc->minor", unread("minor")},
           {R"(asm("" : "+m"((fc->users[1])));)", "fc->users[1]",
            unread("users")},
           {"set_bit(1, &fc->state);", "&fc->state",
            address("fuse_conn.state")},
           {"test_and_set_bit(1, &fc->state);", "&fc->state",
            address("fuse_conn.state")},
           {"takes(__extension__ fc->minor);", "fc->minor", unread("minor")},
           {R"(asm("" : : "m"(fc->minor));)", "fc->minor", unread("minor")},
           {"IN_MEMORY(*&fc->minor);", "IN_MEMORY(*&fc->minor)", minor},
           {"smp_load_acquire(({ IN_MEMORY(fc->minor); (unsigned *)0; }));",
            "smp_load_acquire(({ IN_MEMORY(fc->minor); (unsigned *)0; }))",
            unread("minor")},
           {"*gives_back(&fc->minor) = 1;", "&fc->minor", minor},
           {"gives_number(&fc->minor);", "&fc->minor", minor},
           {"gives_within(&fc->minor);", "&fc->minor", minor},
           {"unsigned *to; ends_at(&fc->minor, &to);", "&fc->minor", minor},
           {"unsigned to[2]; ends_in(&fc->minor, to);", "&fc->minor", minor},
           {"unsigned long to; ends_as(&fc->minor, &to);", "&fc->minor", minor},
           {"extern struct fuse_dev *dev;"
            "*(unsigned __int128 *)&dev->fc = 0;",
            "&dev->fc", address("fuse_dev.fc")},
           {"extern struct fuse_dev *dev;"
            "struct later *at = (void *)&dev->fc;",
            "&dev->fc", address("fuse_dev.fc")},
           {"extern struct fuse_dev *dev; (&dev->fc)[1] = 0;", "&dev->fc",
            address("fuse_dev.fc")},
           {"extern struct fuse_dev *dev; *(&dev->fc + 1) = 0;", "&dev->fc",
            address("fuse_dev.fc")},
           {"struct fuse_conn *at __attribute__((cleanup(frees))) = other;",
            "struct fuse_conn *at __attribute__((cleanup(frees))) = other;",
            "runs frees on a struct, and no call says so"},
           {"struct fuse_backing at __attribute__((cleanup(frees)));",
            "struct fuse_backing at __attribute__((cleanup(frees)));",
            "runs frees on a struct, and no call says so"},
           {R"(asm("" : "=m"(*fc));)", "*fc", assembled},
           {R"(asm("" : : "r"(fc) : "memory");)", "fc", assembled},
           {R"(asm("" : : "r"((char *)fc + 8) : "memory");)", "(char *)fc + 8",
            assembled},
           {R"(asm("" : "=m"(*(struct iovec *)fc));)", "*(struct iovec *)fc",
            assembled},
           {R"(asm("" : "=m"(fc->users));)", "fc->users", assembled},
           {"sneaks(&fc->minor);", "&fc->minor", minor},
           {"hands_on(&fc->minor);", "&fc->minor", minor},
           {"keeps(&fc->minor);", "&fc->minor", minor},
           {"asks(&fc->minor);", "&fc->minor", minor},
           {"unsigned *at = &fc->congestion_threshold; changes(at);",
            "&fc->congestion_threshold", threshold},
           {"unsigned none, *at = &fc->congestion_threshold; at = &none;"
            "*at = 1;",
            "&fc->congestion_threshold", threshold},
           {"static unsigned *at; at = &fc->congestion_threshold; *at = 1;",
            "&fc->congestion_threshold", threshold},
           {"(&fc->congestion_threshold)[0] = 1;", "&fc->congestion_threshold",
            threshold},
           {"union { unsigned got; } u;"
            " SETS_BIT(u.got, *&fc->congestion_threshold);",
            "SETS_BIT(u.got, *&fc->congestion_threshold)", threshold},
           {"*(unsigned long *)&fc->congestion_threshold = 1;",
            "&fc->congestion_threshold", threshold},
           {"unsigned *at __attribute__((cleanup(cleans))) ="
            " &fc->congestion_threshold;",
            "&fc->congestion_threshold", threshold},
           {"unsigned *at = &*&fc->congestion_threshold; at++; *at = 1;",
            "&fc->congestion_threshold", threshold},
           {"unsigned *at = &fc->congestion_threshold, *to = at; *to = 1;",
            "&fc->congestion_threshold", threshold},
           {"unsigned *at = &fc->congestion_threshold;"
            "set_bit(1, (unsigned long *)at);",
            "&fc->congestion_threshold", threshold},
           {"struct { int n; } one, *at = (void *)&fc->congestion_threshold;"
            "at->n = 1;",
            "&fc->congestion_threshold", threshold},
           {"unsigned *at = (void *)&(fc->limits.most); *at = 1;",
            "&(fc->limits.most)", address("fuse_conn.most")},
           {"extern struct kiocb *io; struct file **at = &io->ki_filp;"
            " *at = 0;",
            "&io->ki_filp", address("kiocb.ki_filp")},
           {"struct address_space pages = {.host = fc->root};",
            "{.host = fc->root}", fills},
           {"extern struct kiocb *io; memset(io, 0, sizeof(*io));",
            "memset(io, 0, sizeof(*io))", clears},
           {"extern struct pipe_buffer *to, *from; *to = *from;", "*from",
            copies},
           {"struct inode **at = &fc->root; *at = 0;", "&fc->root",
            address("fuse_conn.root")},
           {"unsigned *at; at = &fc->minor; *at = 1;", "&fc->minor", minor},
           {"unsigned *at = &file->f_mode; *at = 1;", "&file->f_mode",
            address("file.f_mode")},
           {"LATER(&fc->minor);", "LATER(&fc->minor)", minor},
           {"\n#undef smp_load_acquire\n#define smp_load_acquire LATER\n"
            "smp_load_acquire(&fc->minor);",
            "smp_load_acquire(&fc->minor)", minor},
           {"unsigned *at = &fc->minor, *to = at; *to = 1;", "&fc->minor",
            minor},
           {"changes(&fc->minor);", "&fc->minor", minor},
           {"prints(\"%p\", &fc->minor);", "&fc->minor", minor},
           {"takes(!&fc->minor);", "&fc->minor", minor},
           {"writes(&fc->minor);", "&fc->minor", minor},
           {"fc->ops->send(&fc->minor == 0);"
            "((void (*)(unsigned *))fc->ops->send)(&fc->minor);",
            "&fc->minor", minor},
           {"(&fc->minor)[0] = 1;", "&fc->minor", minor},
           {"(*&fc->minor)++;", "&fc->minor", minor},
           {"unsigned *at = &*&fc->minor; *at = 1;", "&fc->minor", minor},
           {"WRITE_ONCE(fc->minor, 1);", "WRITE_ONCE(fc->minor, 1)", minor},
           {"xchg(&fc->minor, 1);", "xchg(&fc->minor, 1)", minor},
           {R"(asm("" : "=m"(*&fc->minor));)", "&fc->minor", minor},
           {"set_bit(1, (unsigned long *)&fc->minor);", "&fc->minor", minor},
           {"counts((unsigned long)&fc->minor);", "&fc->minor", minor},
           {"changes(&header->len);", "&header->len",
            address("fuse_in_header.len")},
           {"void **at = &file->private_data; *at = 0;", "&file->private_data",
            address("file.private_data")},
           {"struct fuse_conn next = {.no_access = 1}; takes(next.minor);",
            "{.no_access = 1}", fills},
           {"struct fuse_conn next = {.limits = {1}}; takes(next.minor);",
            "{.limits = {1}}", fills},
           {"struct fuse_forget_one one = {.nlookup = 9}; takes(one.nodeid);",
            "{.nlookup = 9}", fills},
           {"*state = (struct fuse_copy_state){.skip_folio_copy = 1};",
            "{.skip_folio_copy = 1}", fills},
           {"struct fuse_args next = {.opcode = 1}; takes(next.opcode);",
            "{.opcode = 1}", fills},
           {"struct fuse_args_pages next = {.args = {.opcode = 1}};"
            "takes(next.n);",
            "{.opcode = 1}", fills},
           {"extern struct fuse_folio_desc *desc;"
            "*desc = (struct fuse_folio_desc){.length = 1};",
            "{.length = 1}", fills},
           {"fc->limits = (typeof(fc->limits)){.most = 1};", "{.most = 1}",
            fills},
           {"*fc = (struct fuse_conn){0};", "*fc = (struct fuse_conn){0}",
            clears},
           {"memset(fc, 0, sizeof(*fc));", "memset(fc, 0, sizeof(*fc))",
            clears},
           {"memset(&fc->limits, 0, sizeof(fc->limits));",
            "memset(&fc->limits, 0, sizeof(fc->limits))", clears},
           {"struct fuse_conn made(void); *fc = made();", "made()",
            "gives a struct at once"},
           {"*fc = *other;", "*other", copies},
           {"*(struct fuse_conn *)file = *(struct fuse_conn *)header;",
            "*(struct fuse_conn *)header", copies},
           {"extern struct fuse_in_header *from; *header = *from;", "*from",
            copies},
           {"extern struct fuse_folio_desc *from; struct fuse_folio_desc next ="
            " *from; takes(next.length);",
            "*from", copies},
           {"fc->limits = other->limits;", "other->limits", copies},
           {"struct { struct fuse_conn fc; } a = {{0}}, b = {{0}}; a = b;", "b",
            copies},
           {"struct fuse_conn next = *fc; takes(next.minor);", "*fc", copies},
           {"memcpy(fc, other, sizeof(*fc));", "memcpy(fc, other, sizeof(*fc))",
            bytes},
           {"memcpy(header, file, sizeof(*header));",
            "memcpy(header, file, sizeof(*header))", bytes},
           {"copy_from_user(fc, 0, sizeof(*fc));",
            "copy_from_user(fc, 0, sizeof(*fc))", handed},
           {"finds(header);", "finds(header)", handed},
           {"finds((char *)fc + 8);", "finds((char *)fc + 8)", handed},
           {"finds((void *)(8 + (unsigned long)fc));",
            "finds((void *)(8 + (unsigned long)fc))", handed},
           {"finds((void *)((unsigned long)fc + 8 + 8));",
            "finds((void *)((unsigned long)fc + 8 + 8))", handed},
           {"finds((void *)((unsigned long)fc & ~7ul));",
            "finds((void *)((unsigned long)fc & ~7ul))", handed},
           {"finds(header ? (void *)fc : 0);", "finds(header ? (void *)fc : 0)",
            handed},
           {"finds(header ? 0 : (void *)fc);", "finds(header ? 0 : (void *)fc)",
            handed},
           {"finds((void *)fc ?: 0);", "finds((void *)fc ?: 0)", handed},
           {"struct fuse_conn own; memset(header ? fc : &own, 0, 8);",
            "memset(header ? fc : &own, 0, 8)", clears},
           {"struct fuse_conn own; memset(header ? &own : fc, 0, 8);",
            "memset(header ? &own : fc, 0, 8)", clears},
           {"old(fc);", "old(fc)", handed},
           {"extern struct fuse_makers *by; by->fill(fc);", "by->fill(fc)",
            handed},
           {"extern struct fuse_makers *by; *fc = by->made();", "by->made()",
            "gives a struct at once"},
           {"*fc = ({ (struct fuse_conn){0}; });",
            "*fc = ({ (struct fuse_conn){0}; })", clears},
           {"struct fuse_release_in in = {.flags = 1, .fh = 9};"
            "takes(in.flags);",
            "{.flags = 1, .fh = 9}", fills},
           {"memset((void *)fc + 8, 0, 1);", "memset((void *)fc + 8, 0, 1)",
            clears},
           {"kmem_cache_shrink(fc);", "kmem_cache_shrink(fc)", handed},
           {"idr_alloc_cyclic(fc);", "idr_alloc_cyclic(fc)", handed},
           {"iomap_file_buffered_write(fc);", "iomap_file_buffered_write(fc)",
            handed},
           {"puts_to_user(header);", "puts_to_user(header)", handed},
           {"sort(fc, 1);", "sort(fc, 1)", handed},
           {"set_delayed_call(0, 0, fc);", "set_delayed_call(0, 0, fc)",
            handed},
           {"struct fuse_args next = {.page_zeroing = 1, .opcode = 1};"
            "takes(next.opcode);",
            "{.page_zeroing = 1, .opcode = 1}", fills},
           {"extern struct fuse_args *args;"
            "*args = (struct fuse_args){.page_zeroing = 1};",
            "{.page_zeroing = 1}", fills},
           {"memset(state, 1, sizeof(*state));",
            "memset(state, 1, sizeof(*state))", bytes},
       }) {
    EXPECT_THAT(
        RowsOf(absl::StrCat(
            "void writes(unsigned *at) { *at = 1; }"
            "void form(struct fuse_conn *fc, struct fuse_conn *other,"
            " struct file *file, struct fuse_copy_state *state,"
            " struct fuse_in_header *header) {",
            code, "}")),
        ElementsAre(absl::StrCat("k fs/fuse/dir.c:form not derived: what it "
                                 "stores and calls: `",
                                 form, "` ", why)))
        << code;
  }
}

// No proof: what Clang makes of C has no model to prove against. None tried.
TEST(UnseenFormsTest, WhatAPassSeesIsNone) {
  EXPECT_THAT(RowsOf(R"(
struct fuse_iqueue_ops table = {.send = takes};
void fuse_fill_super(struct file *file) { void **at = &file->private_data; *at = 0; }
void fuse_copy_init(struct fuse_copy_state *cs) {
  memset(cs, 0, sizeof(*cs));
}
struct inode first = {.number = 1};
unsigned reads(const unsigned *at) {
  typeof(*at) first = *at;
  return first + at[sizeof(*at)];
}
int sees(struct fuse_conn *fc, struct fuse_args *args, struct iovec *vec,
         struct fuse_copy_state *state, struct fuse_req *req) {
  struct fuse_folio_desc none = {.length = 1};
  struct fuse_args_pages pages = {.n = 1};
  struct { int n; } plain = {1};
  struct fuse_copy_state own;
  struct fuse_poll_in in = {.fh = 9};
  struct fuse_release_in release = {.flags = 1, .fh = 0};
  struct fuse_conn zero = {0}, same = {.limits = {0}};
  unsigned local = 1, *at = &local, **to = &at;
  struct fuse_conn **from = &fc;
  args->end(args);
  (*args->end)(args);
  fc->ops->send(1);
  table.send(1);
  args->ops.send(1);
  takes(*(unsigned *)&fc->root->number);
  changes(&fc->root->number);
  refcount_set(&fc->count, 1);
  looks(&fc->minor);
  memset(&own, 0, sizeof(own));
  copy_from_user(&in, vec, sizeof(in));
  extern struct fuse_backing *backing;
  idr_alloc_cyclic(backing);
  extern struct file *file;
  iomap_file_buffered_write(file);
  fput(file);
  kmem_cache_free(fc);
  (void)__builtin_constant_p(fc);
  kvfree_call_rcu(0, backing);
  copy_to_user(state, fc, sizeof(*fc));
  extern struct fuse_iext *extents;
  sort(extents, 2);
  struct fuse_args_pages read = {.args = {.out_pages = 1, .page_zeroing = 1}};
  takes(read.n);
  finds(vec, state, state = state);
  counts((char *)fc - (char *)state);
  finds(vec + 1);
  extern struct fuse_makers *by;
  by->fill(vec);
  by->ends(fc);
  prints("%p", state);
  memcpy(vec, &fc->vec, sizeof(*vec));
  fc->vec = *vec;
  asm volatile("" : : "r"(*&fc->minor));
  union { unsigned got; } unnamed;
  asm("" : "=r"(unnamed.got));
  set_bit(1, &req->flags);
  test_bit(1, &fc->state);
  WRITE_ONCE(fc->congestion_threshold, 1);
  smp_store_release(&fc->congestion_threshold, 1);
  unsigned *low = &fc->congestion_threshold, *same_low = low;
  typeof(*low) least = 1;
  *&*low += least;
  (*low)++;
  looks((void *)fc->users);
  *low = READ_ONCE(*same_low);
  fc->minor = fc->no_access++;
  fc->users[1] += 2;
  (void)fc->minor;
  extern struct fuse_dev *dev;
  struct fuse_conn **where = &dev->fc;
  *where = fc;
  HOOKED(fc);
  return reads(&fc->minor) + READ_ONCE(fc->minor) + *&fc->minor + in.fh + release.flags +
         smp_load_acquire(&fc->minor) + (&fc->minor == at) + none.length +
         zero.minor + same.minor + **to + (*from)->users[1] + -local;
}
)"),
              IsEmpty());
  EXPECT_THAT(RowsOf(R"(
void finishes(struct fuse_args *args) {}
void gives(struct fuse_args *args) { args->end = finishes; args->end(args); }
)"),
              IsEmpty());
  EXPECT_THAT(RowsOf(R"(
unsigned loads(struct fuse_conn *fc) {
  asm("" : : "r"(fc->minor));
  return unlikely(!smp_load_acquire(&fc->congestion_threshold));
}
)"),
              IsEmpty());
  EXPECT_THAT(RowsOf(R"(
void fuse_dev_splice_write(struct pipe_buffer *to, struct pipe_buffer *from) {
  *to = *from;
}
void fuse_get_link(struct kiocb *io, struct folio *folio) {
  long *pos = &io->ki_pos;
  *pos = 1;
  struct address_space mapped = {.order = 1, .host = 0};
  struct list_head empty = {&empty, &empty};
  set_delayed_call(0, 0, folio);
}
)"),
              IsEmpty());
}

// No proof: what Clang makes of C has no model to prove against. None tried.
TEST(UnseenFormsTest, WhatLeavesTheStructThatItIsGivenIsNone) {
  EXPECT_THAT(RowsOf(R"(
int lets(struct fuse_conn *fc, struct fuse_dev *dev, unsigned *less, char *name) {
  struct fuse_conn *own __attribute__((cleanup(__free_kfree))) = 0;
  char *text __attribute__((cleanup(frees))) = name;
  struct fuse_conn **at = (struct fuse_conn **)(void *)&dev->fc;
  asm("" : "=m"(*name) : "r"(less));
  return compares(&fc->minor, dev, less) + (&dev->fc == at);
}
)"),
              IsEmpty());
  for (std::string_view macro :
       {"xchg", "cmpxchg", "smp_load_acquire", "smp_store_release",
        "rcu_assign_pointer"}) {
    EXPECT_THAT(
        RowsOf(absl::StrCat(
            "\n# 1 \"/src/include/linux/atomic.h\"\n#undef ", macro,
            "\n#define ", macro,
            R"((v) ({ typeof(v) __v = (v); asm("" : "+r"(__v)); __v; }))",
            "\n# 1 \"/src/fs/fuse/dir.c\"\n"
            "int keeps_it(struct fuse_conn *fc) { return !",
            macro, "(fc); }")),
        IsEmpty())
        << macro;
  }
}

// No proof: what Clang makes of C has no model to prove against. None tried.
TEST(UnseenFormsTest, AVariableOfAFileIsAskedToo) {
  EXPECT_THAT(
      RowsOf("struct fuse_conn first = {.minor = 1}, none;\n"
             "# 1 \"/src/include/linux/late.h\"\n"
             "struct fuse_conn other = {.minor = 1};"),
      ElementsAre(AllOf(StartsWith("k fs/fuse/dir.c:first not derived: "),
                        HasSubstr("fills a struct at once"))));
}

// What is known of one function is so of one struct there, and of what it does
// with that; and a struct of the tracer's file is the tracer's.
// No proof: what Clang makes of C has no model to prove against. None tried.
TEST(UnseenFormsTest, WhatIsKnownOfAPlaceIsOfOneFormThere) {
  for (const auto &[code, why] :
       std::vector<std::pair<std::string_view, std::string_view>>{
           {"void fuse_conn_init(struct fuse_conn *fc) {"
            "  memset(fc, 0, sizeof(*fc)); }",
            ""},
           {"void fuse_conn_init(struct fuse_conn *fc, struct fuse_conn *of) {"
            "  *fc = *of; }",
            "copies a struct at once"},
           {"void fuse_conn_init(struct fuse_iqueue_ops *ops) {"
            "  memset(ops, 0, sizeof(*ops)); }",
            "clears a struct that may be in use"},
           {"void fuse_read_single_forget(void) {"
            "  struct fuse_forget_in arg = {.nlookup = 1}; takes(arg.nlookup);"
            "}",
            ""},
           {"void fuse_uring_copy_to_ring(struct fuse_in_header *header) {"
            "  struct fuse_in_header in = *header; takes(in.len); }",
            ""},
           {"void fuse_uring_copy_to_ring(struct fuse_in_header *header) {"
            "  memset(header, 0, sizeof(*header)); }",
            "clears a struct that may be in use"},
           {"\n# 1 \"/src/fs/fuse/./fuse_trace.h\"\n"
            "struct trace_event_raw { unsigned len; };"
            "void traces(struct trace_event_raw *entry, struct fuse_req *req) {"
            "  *entry = (struct trace_event_raw){.len = 1}; finds(entry); }",
            ""},
           {"\n# 1 \"/src/fs/fuse/./fuse_trace.h\"\n"
            "void traces(struct fuse_req *req) {"
            "  *req = (struct fuse_req){.flags = 1}; }",
            "fills a struct at once"},
       }) {
    std::vector<std::string> rows = RowsOf(code);
    if (why.empty()) {
      EXPECT_THAT(rows, IsEmpty()) << code;
    } else {
      EXPECT_THAT(rows, ElementsAre(HasSubstr(why))) << code;
    }
  }
}

// Those of `fields` that `source`, of a pass, names in a literal.
std::vector<std::string_view> NamedOf(std::span<const std::string_view> fields,
                                      std::string_view source) {
  std::vector<std::string_view> named;
  for (std::string_view each : fields) {
    std::string_view field = each.substr(0, each.find(' '));
    if (absl::StrContains(source, absl::StrCat("\"", field, "\"")) ||
        absl::StrContains(source, absl::StrCat("\"", field, " "))) {
      named.push_back(each);
    }
  }
  return named;
}
std::vector<std::string_view> NamedUnseen(std::string_view source) {
  return NamedOf(FieldsStoredUnseen(), source);
}

// Each `STRUCT.FIELD` that `source` names in a literal, of a struct that
// `header` declares.
std::vector<std::string_view> NamedOfMessages(std::string_view source,
                                              std::string_view header) {
  std::vector<std::string_view> named;
  for (std::string_view each : absl::StrSplit(source, '"')) {
    std::string_view record = each.substr(0, each.find('.'));
    if (record != each &&
        absl::StrContains(header, absl::StrCat("struct ", record, " {"))) {
      named.push_back(each);
    }
  }
  return named;
}

// Each `STRUCT.FIELD` that `source` names in a literal, of a struct that has no
// name of fs/fuse or of its messages.
std::vector<std::string_view> NamedOutside(std::string_view source) {
  std::vector<std::string_view> named;
  for (std::string_view each : absl::StrSplit(source, '"')) {
    std::string_view name = each.substr(0, each.find(' '));
    std::vector<std::string_view> parts = absl::StrSplit(name, '.');
    auto is_name = [](std::string_view part) {
      return !part.empty() && absl::c_all_of(part, [](char c) {
        return absl::ascii_isalnum(static_cast<unsigned char>(c)) || c == '_';
      });
    };
    if (parts.size() == 2 && absl::c_all_of(parts, is_name) &&
        !absl::StartsWith(name, "fuse_") &&
        !absl::c_linear_search(
            std::to_array<std::string_view>({"c", "cc", "h", "txt"}),
            parts[1])) {
      named.push_back(name);
    }
  }
  return named;
}

// What NamedOutside may find in the file at `path` that is not in the gate. The
// first is the text of a fixture. The second tells a cast that loads one, and
// nobody asks who stores it: fdget gives the whole struct.
std::string_view NamedBesides(std::string_view path) {
  if (absl::EndsWith(path, "/heap_fixture.cc")) {
    return "ap.args";
  }
  return absl::EndsWith(path, "/syntax_gate.cc") ? "fd.word" : "none besides";
}

// A pass that asks who stores a field is told of no store that has no name, so
// it may name none of which UnseenForms lets one pass.
// No proof: the text of C++ has no model to prove against. None tried.
TEST(UnseenFormsTest, NoPassNamesAFieldThatIsStoredUnseen) {
  EXPECT_THAT(NamedUnseen(R"(return name == "fuse_conn.ring";)"),
              ElementsAre("fuse_conn.ring"));
  EXPECT_THAT(NamedUnseen(R"(name == "fuse_conn.ring_of"; // fuse_conn.ring)"),
              IsEmpty());
  EXPECT_THAT(
      NamedOfMessages(R"("fuse_a.b", "fuse_a", "fuse_c.d")", "struct fuse_a {"),
      ElementsAre("fuse_a.b"));
  EXPECT_THAT(
      NamedOutside(
          R"("a_b.cd", "a.h", "fuse_a.b", "a b.c", "a.b c", ".", "a.-")"),
      ElementsAre("a_b.cd", "a.b"));
  absl::StatusOr<std::string> messages =
      ReadFileToString(RequiredArgument("MESSAGES"));
  ASSERT_THAT(messages, IsOk());
  std::string sources = RequiredArgument("SOURCES");
  EXPECT_THAT(sources, HasSubstr("/lookups.cc"));
  for (std::string_view path :
       absl::StrSplit(sources, ' ', absl::SkipEmpty())) {
    absl::StatusOr<std::string> source = ReadFileToString(path);
    ASSERT_THAT(source, IsOk()) << path;
    // The file that the functions of `file.private_data in FUNC` store in is
    // the /dev/fuse that is mounted, and these ask for the files of a mount.
    bool of_files =
        absl::c_any_of(std::to_array<std::string_view>(
                           {"counted_code.h", "end_gate.cc", "opens.cc",
                            "references.cc", "syntax_gate.cc"}),
                       [&](std::string_view one) {
                         return absl::EndsWith(path, absl::StrCat("/", one));
                       });
    EXPECT_THAT(NamedUnseen(*source),
                Each(of_files ? StartsWith("file.private_data in ")
                              : StartsWith("none may be named")))
        << path;
    EXPECT_THAT(NamedOf(FieldsUnasked(), *source), IsEmpty()) << path;
    EXPECT_THAT(NamedOfMessages(*source, *messages),
                Each(AnyOfArray(FieldsNamed())))
        << path;
    EXPECT_THAT(NamedOutside(*source),
                Each(AnyOf(NamedBesides(path), AnyOfArray(FieldsAsked()))))
        << path;
    if (!absl::StrContains(*source, "BitOpOf(")) {
      EXPECT_THAT(NamedOf(FieldsOfBits(), *source), IsEmpty()) << path;
    }
  }
}

// No proof: the texts of two files have no model to prove against. None tried.
TEST(UnseenFormsTest, EachPlaceThatNobodyReadIsAGap) {
  absl::StatusOr<std::string> file = ReadFileToString(RequiredArgument("GAPS"));
  ASSERT_THAT(file, IsOk());
  absl::StatusOr<std::vector<RowGap>> gaps = ReadRowGaps(*file);
  ASSERT_THAT(gaps, IsOk());
  std::string said;
  for (const RowGap &gap : *gaps) {
    if (gap.kind == kEveryKind) {
      absl::StrAppend(&said, " ", gap.words);
    }
  }
  std::vector<std::string_view> words =
      absl::StrSplit(said, absl::ByAnyChar(" ,"));
  for (std::string_view place : WholesUnread()) {
    EXPECT_THAT(words, Contains(place.substr(place.rfind(' ') + 1)));
  }
}

}  // namespace
}  // namespace dcfs

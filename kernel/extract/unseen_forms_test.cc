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
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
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

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::testing::AllOf;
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
struct inode { unsigned number; };
struct file { unsigned f_mode; void *private_data; };
struct iovec { void *base; size_t len; };
void *memset(void *p, int c, size_t n), *memcpy(void *to, const void *from, size_t n);
void prints(const char *how, ...), looks(const unsigned *at), changes(unsigned *at), takes(int n);
void set_bit(long nr, unsigned long *at), counts(unsigned long at);
_Bool test_bit(long nr, const unsigned long *at);
_Bool test_and_set_bit(long nr, unsigned long *at);
#define smp_load_acquire(p) ({ typeof(p) __p = (p); typeof(*p) __v; \
  asm("ldar %0, %1" : "=r"(__v) : "Q"(*__p)); __v; })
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
# 1 "/src/fs/fuse/fuse_i.h"
struct fuse_iqueue_ops { void (*send)(int); };
struct fuse_args { int opcode; void (*end)(struct fuse_args *);
                   struct fuse_iqueue_ops ops; };
struct fuse_conn { unsigned minor, no_access; refcount_t count; struct inode *root;
                   const struct fuse_iqueue_ops *ops; struct { unsigned most; } limits;
                   struct iovec vec; int users[2]; unsigned long state;
                   unsigned congestion_threshold; };
struct fuse_req { unsigned long flags; };
struct fuse_dev { struct fuse_conn *fc; };
struct fuse_hooks { void (*all[2])(int); };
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
  std::string copies = "copies a struct at once";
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
           {"struct inode **at = &fc->root; *at = 0;", "&fc->root",
            address("fuse_conn.root")},
           {"unsigned *at; at = &fc->minor; *at = 1;", "&fc->minor", minor},
           {"unsigned *at = &file->f_mode; *at = 1;", "&file->f_mode",
            address("file.f_mode")},
           {"LATER(&fc->minor);", "LATER(&fc->minor)", minor},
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
           {"*fc = *other;", "*other", copies},
           {"struct fuse_conn next = *fc; takes(next.minor);", "*fc", copies},
           {"memcpy(fc, other, sizeof(*fc));", "memcpy(fc, other, sizeof(*fc))",
            bytes},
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
struct inode first = {.number = 1};
unsigned reads(const unsigned *at) {
  typeof(*at) first = *at;
  return first + at[sizeof(*at)];
}
int sees(struct fuse_conn *fc, struct fuse_args *args, struct iovec *vec,
         struct fuse_copy_state *state, struct fuse_req *req) {
  struct fuse_args none = {.opcode = 1};
  struct fuse_forget_in in = {.nlookup = 9};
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
  memset(state, 0, sizeof(*state));
  memcpy(vec, &fc->vec, sizeof(*vec));
  fc->vec = *vec;
  asm volatile("" : : "m"(*&fc->minor));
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
  return reads(&fc->minor) + READ_ONCE(fc->minor) + *&fc->minor + in.nlookup +
         smp_load_acquire(&fc->minor) + (&fc->minor == at) + none.opcode +
         zero.minor + same.minor + **to + (*from)->users[1] + -local;
}
)"),
              IsEmpty());
  EXPECT_THAT(RowsOf(R"(
void finishes(struct fuse_args *args) {}
void gives(struct fuse_args *args) { args->end = finishes; args->end(args); }
)"),
              IsEmpty());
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

// A pass that asks who stores a field is told of no store that has no name, so
// it may name none of which UnseenForms lets one pass.
// No proof: the text of C++ has no model to prove against. None tried.
TEST(UnseenFormsTest, NoPassNamesAFieldThatIsStoredUnseen) {
  EXPECT_THAT(NamedUnseen(R"(return name == "fuse_conn.ring";)"),
              ElementsAre("fuse_conn.ring"));
  EXPECT_THAT(NamedUnseen(R"(name == "fuse_conn.ring_of"; // fuse_conn.ring)"),
              IsEmpty());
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
    if (!absl::StrContains(*source, "BitOpOf(")) {
      EXPECT_THAT(NamedOf(FieldsOfBits(), *source), IsEmpty()) << path;
    }
  }
}

}  // namespace
}  // namespace dcfs

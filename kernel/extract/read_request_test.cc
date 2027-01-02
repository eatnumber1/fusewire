// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// How much of a request a read copies (read_request.h), of a small dev.c with
// the shapes of the kernels' own, and of one change of it at a time.
#include "kernel/extract/read_request.h"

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
using ::testing::HasSubstr;
using ::testing::IsEmpty;

constexpr std::string_view kTypes = R"(
typedef unsigned long size_t;
typedef unsigned long long u64;
int ask(void);
long wait(void *p);
void look(void *p);
static int limit = 8192;
struct list { struct list *next, *prev; };
void list_move(struct list *from, struct list *to);
struct fuse_in_header { unsigned len, opcode; u64 unique; u64 nodeid; };
struct fuse_interrupt_in { u64 unique; };
struct fuse_in_arg { unsigned size; const void *value; };
struct fuse_arg { unsigned size; void *value; };
struct fuse_args {
  unsigned opcode; unsigned char in_numargs; _Bool in_pages:1;
  struct fuse_in_arg in_args[4]; void (*end)(struct fuse_args *args, int error);
};
struct fuse_req {
  struct list list; struct fuse_args *args; unsigned long flags;
  struct { struct fuse_in_header h; } in; struct { int error; } out;
};
struct fuse_copy_state {
  struct fuse_req *req; void *pg; _Bool write:1; _Bool skip_folio_copy:1;
};
struct queue { struct list pending; int connected; int interrupts; };
int fuse_copy_one(struct fuse_copy_state *cs, void *val, unsigned size);
int fuse_copy_folios(struct fuse_copy_state *cs, unsigned nbytes, int zeroing);
)";

constexpr std::string_view kRead = R"(
int fuse_copy_args(struct fuse_copy_state *cs, unsigned numargs,
                   unsigned argpages, struct fuse_arg *args, int zeroing) {
  int err = 0;
  unsigned i;
  for (i = 0; !err && i < numargs; i++) {
    struct fuse_arg *arg = &args[i];
    if (i == numargs - 1 && argpages)
      err = fuse_copy_folios(cs, arg->size, zeroing);
    else
      err = fuse_copy_one(cs, arg->value, arg->size);
  }
  return err;
}
static void fuse_copy_finish(struct fuse_copy_state *cs) {
  if (cs->pg) look(cs->pg);
  cs->pg = ((void *)0);
}
static void fuse_send_one(struct fuse_req *req) {
  req->in.h.len = sizeof(struct fuse_in_header);
}
static void fuse_request_end(struct fuse_req *req) {
  if (req->args->end) req->args->end(req->args, req->out.error);
  if (ask()) fuse_send_one((struct fuse_req *)wait(0));
}
static int read_interrupt(struct fuse_copy_state *cs) {
  struct fuse_in_header ih = {.opcode = 36, .len = sizeof(ih) + 8};
  struct fuse_interrupt_in arg = {.unique = ask()};
  int err = fuse_copy_one(cs, &ih, sizeof(ih));
  if (!err) err = fuse_copy_one(cs, &arg, sizeof(arg));
  fuse_copy_finish(cs);
  return err ? err : ih.len;
}
static long fuse_dev_do_read(struct queue *q, struct fuse_copy_state *cs,
                             size_t nbytes) {
  long err;
  struct fuse_req *req;
  struct fuse_args *args;
  unsigned reqsize;
  if (nbytes < limit) return -22;
restart:
  err = ({
    __label__ out; long failed;
    for (;;) { failed = wait(q); if (failed || ask()) goto out; }
    out: (int)failed;
  });
  if (err) return err;
  if (q->interrupts) return read_interrupt(cs);
  req = (struct fuse_req *)((char *)q->pending.next -
                            __builtin_offsetof(struct fuse_req, list));
  args = req->args;
  reqsize = req->in.h.len;
  if (nbytes < reqsize) {
    req->out.error = -5;
    fuse_request_end(req);
    goto restart;
  }
  list_move(&req->list, &q->pending);
  cs->req = req;
  err = fuse_copy_one(cs, &req->in.h, sizeof(req->in.h));
  if (!err)
    err = fuse_copy_args(cs, args->in_numargs, args->in_pages,
                         (struct fuse_arg *)args->in_args, 0);
  fuse_copy_finish(cs);
  if (!q->connected) {
    err = -19;
    goto out_end;
  }
  if (err) {
    req->out.error = -5;
    goto out_end;
  }
  if (!(req->flags & 1)) {
    err = reqsize;
    goto out_end;
  }
  return reqsize;
out_end:
  fuse_request_end(req);
  return err;
}
)";

constexpr std::string_view kArgsRow =
    "k whole fs/fuse/dev.c:fuse_copy_args | the size of each argument at its "
    "value, in order, the last by pages with argpages, or fails";
constexpr std::string_view kReadRow =
    "k read fs/fuse/dev.c:fuse_dev_do_read | in.h | in_args, in order, the "
    "last by pages with in_pages | returns in.h.len, or fails";

std::vector<std::string> Rows(std::string_view code,
                              std::string_view types = kTypes) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit = ParseUnit(
      absl::StrCat(types, code), {"-std=gnu11"}, "/src/fs/fuse/dev.c");
  if (!unit.ok()) {
    return {unit.status().ToString()};
  }
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  return ReadRequestRows("k", contexts, "/src");
}

// `text` with its one `from` made `to`.
std::string With(std::string_view text, std::string_view from,
                 std::string_view to) {
  std::string changed(text);
  EXPECT_EQ(absl::StrReplaceAll({{from, to}}, &changed), 1) << from;
  return changed;
}

constexpr std::string_view kPart = "it copies a part of a request, or what is";

// Changes of kRead, one at a time: what, to what, and why that is refused.
using Changes = std::vector<
    std::tuple<std::string_view, std::string_view, std::string_view>>;

void ExpectRefused(std::string_view function, const Changes &changes) {
  for (const auto &[from, to, why] : changes) {
    EXPECT_THAT(
        Rows(With(kRead, from, to)),
        Contains(AllOf(HasSubstr(absl::StrCat(
                           "k fs/fuse/dev.c:", function,
                           " not derived: how much of a request it copies: ")),
                       HasSubstr(why))))
        << from << " -> " << to;
  }
}

TEST(ReadRequestTest, AReadCopiesAllOfARequest) {
  EXPECT_THAT(Rows(kRead), ElementsAre(kArgsRow, kReadRow));
}

TEST(ReadRequestTest, EachArgumentIsCopiedWhole) {
  ExpectRefused(
      "fuse_copy_args",
      {{"i = 0; !err", "i = 1; !err", "of 1 arguments: it copies nothing"},
       {"!err && i", "i", "of 2 arguments: it copies args[1]"},
       {"i < numargs", "i + 1 < numargs", "it copies nothing"},
       {"i < numargs", "i <= numargs", kPart},
       {"&args[i]", "&args[0]", "it copies args[0], args[0]"},
       {"arg->value, arg->size", "arg->value, arg->size - 1", kPart},
       {"arg->value, arg->size", "arg->value, 8", kPart},
       {"arg->value, arg->size", "arg->value + 1, arg->size", kPart},
       {"arg->value, arg->size", "&arg->value, arg->size", kPart},
       {"arg->value, arg->size", "arg->value, args->size", kPart},
       {"numargs - 1 && argpages", "numargs - 1", "of 1 arguments: "},
       {"numargs - 1 && argpages", "numargs && argpages",
        "of 1 arguments with pages: it copies args[0]"},
       {"arg->size, zeroing", "args->size, zeroing", kPart},
       {"arg->size, zeroing", "arg->size, 0", kPart},
       {"  return err;\n}\nstatic void fuse_copy_finish",
        "  return 0;\n}\nstatic void fuse_copy_finish",
        "of 1 arguments: it copies nothing"},
       {"  return err;\n}\nstatic void fuse_copy_finish",
        "  return ask();\n}\nstatic void fuse_copy_finish",
        "does not say how much"},
       {"    struct fuse_arg *arg = &args[i];\n",
        "    struct fuse_arg *arg = &args[i];\n    arg->size = 1;\n", kPart},
       {"unsigned argpages, struct", "void *argpages, struct",
        "a parameter, is not as it was known"},
       {"    struct fuse_arg *arg = &args[i];\n",
        "    struct fuse_arg *arg = &args[i];\n"
        "    if (ask()) fuse_copy_args(cs, 1, 0, arg, 0);\n",
        "it calls fuse_copy_args"}});
}

TEST(ReadRequestTest, TheRequestIsCopiedWhole) {
  ExpectRefused(
      "fuse_dev_do_read",
      {{"&req->in.h, sizeof(req->in.h)", "&req->in.h, 8", kPart},
       {"&req->in.h, sizeof(req->in.h)", "&req->in.h.opcode, sizeof(req->in.h)",
        kPart},
       {"  err = fuse_copy_one(cs, &req->in.h, sizeof(req->in.h));\n", "",
        "of 0 arguments: it copies nothing"},
       {"  if (!err)\n    err = fuse_copy_args", "  err = fuse_copy_args",
        "of 0 arguments: it copies nothing"},
       {"  if (!err)\n    err = fuse_copy_args",
        "  if (!err && ask())\n    err = fuse_copy_args",
        "of 1 arguments: it copies in.h"},
       {"args->in_numargs,", "args->in_numargs - 1,", ""},
       {"args->in_numargs,", "ask(),", ""},
       {"args->in_pages,", "0,", "with pages: it copies in.h, args[0]"},
       {")args->in_args, 0)", ")(args->in_args + 1), 0)", kPart},
       {"(struct fuse_arg *)args->in_args, 0)", "(struct fuse_arg *)req, 0)",
        kPart},
       {")args->in_args, 0)", ")args->in_args, 1)", kPart},
       {"  cs->req = req;\n", "", kPart},
       {"  cs->req = req;\n", "  cs->req = req + 1;\n", kPart},
       {"  cs->req = req;\n", "  cs->req = req;\n  look(cs);\n", kPart},
       {"  args = req->args;\n",
        "  args = ((struct fuse_req *)wait(q))->args;\n", kPart},
       {"  if (err) {\n    req->out", "  if (err && ask()) {\n    req->out",
        "it copies nothing"},
       {"  return reqsize;\nout_end", "  return reqsize + 1;\nout_end",
        "does not say how much"},
       {"  return reqsize;\nout_end", "  return 0;\nout_end",
        "does not say how much"},
       {"  return reqsize;\nout_end", "  return args->opcode;\nout_end",
        "does not say how much"},
       {"  list_move(&", "  return reqsize;\n  list_move(&",
        "it copies nothing"},
       {"  list_move(&", "  if (ask()) return nbytes;\n  list_move(&",
        "it copies nothing, and does not say how much"},
       {"  list_move(&", "  if (ask()) return 0;\n  list_move(&",
        "it copies nothing, and does not say how much"}});
}

// A part of a request is no message of its own.
TEST(ReadRequestTest, APartOfARequestAloneIsRefused) {
  for (std::string_view part :
       {"&req->in.h, 8", "&req->in.h.opcode, 4", "args->in_args[0].value, 8",
        "(struct fuse_forget_one *)&req->in.h, 8", "req, 8",
        "(void *)(long)ask(), 8", "((void *)0), 8"}) {
    ExpectRefused("fuse_dev_do_read",
                  {{"  cs->req = req;\n",
                    absl::StrCat("  cs->req = req;\n  if (ask()) {\n"
                                 "    err = fuse_copy_one(cs, ",
                                 part, ");\n    return err ? err : 8;\n  }\n"),
                    kPart}});
  }
  // Nor is some of a variable, one with no header before it, or a copy of a
  // request's; what a FORGET has is.
  constexpr std::string_view kHeader = "{.opcode = 36, .len = sizeof(ih) + 8}";
  ExpectRefused("fuse_dev_do_read",
                {{"cs, &ih, sizeof(ih)", "cs, &ih, 8", kPart},
                 {"cs, &ih, sizeof(ih)", "cs, &arg, sizeof(arg)", kPart},
                 {"cs, &arg, sizeof(arg)", "cs, &err, sizeof(err)", kPart},
                 {kHeader, "{.len = 8}; ih.opcode = ask()", kPart},
                 {kHeader, "cs->req->in.h", kPart},
                 {"  cs->req = req;\n",
                  "  cs->req = req;\n  if (ask()) {\n"
                  "    struct fuse_in_header h = req->in.h;\n"
                  "    err = fuse_copy_one(cs, &h, sizeof(h));\n"
                  "    return err ? err : h.len;\n  }\n",
                  kPart},
                 {"  cs->req = req;\n",
                  "  cs->req = req;\n  if (ask()) {\n"
                  "    err = fuse_copy_one(cs, &reqsize, sizeof(reqsize));\n"
                  "    return err ? err : 4;\n  }\n",
                  kPart}});
  EXPECT_THAT(
      Rows(absl::StrCat(
          "struct fuse_forget_one { u64 nodeid, nlookup; };",
          With(kRead, "  int err = fuse_copy_one(cs, &ih, sizeof(ih));\n",
               "  struct fuse_forget_one *one = wait(0);\n"
               "  int err = fuse_copy_one(cs, &ih, sizeof(ih));\n"
               "  if (!err) err = fuse_copy_one(cs, one, sizeof(*one));\n"))),
      ElementsAre(kArgsRow, kReadRow));
}

// Who is given a request, or changes one, may change what is copied.
TEST(ReadRequestTest, ARequestThatIsChangedIsRefused) {
  for (std::string_view change :
       {"req->in.h.len = 8;", "req->args = 0;", "args->in_args[0].size = 1;",
        "((struct fuse_args *)wait(q))->in_numargs = 1;", "look(args);",
        "fuse_send_one((struct fuse_req *)wait(q));"}) {
    // Before the header is copied, and after.
    ExpectRefused(
        "fuse_dev_do_read",
        {{"  cs->req = req;\n", absl::StrCat("  cs->req = req;\n", change), ""},
         {"  if (!err)\n    err = fuse_copy_args",
          absl::StrCat("  ", change, "\n  if (!err)\n    err = fuse_copy_args"),
          ""}});
  }
  ExpectRefused(
      "fuse_dev_do_read",
      {{"  if (!err)\n    err = fuse_copy_args",
        "  look(&req->in.h);\n  if (!err)\n    err = fuse_copy_args", kPart}});
}

TEST(ReadRequestTest, WhatIsBesideTheCopyDoesNotMatter) {
  for (std::string_view beside :
       {"  int held __attribute__((cleanup(look))) = 0;\n",
        "  if (__builtin_expect(ask(), 0)) return -5;\n",
        "  __asm__(\"\" : : \"r\"(&req->flags));\n",
        "  *(int *)(unsigned long)ask() = 1;\n",
        "  { int two[2]; if (two[ask()]) return -5; }\n",
        "  static int seen; seen = 1;\n",
        "  { int two[2] = {1, 2}; two[ask()] = 3; look(two); }\n"}) {
    EXPECT_THAT(Rows(With(kRead, "  cs->req = req;\n",
                          absl::StrCat(beside, "  cs->req = req;\n"))),
                ElementsAre(kArgsRow, kReadRow))
        << beside;
  }
}

TEST(ReadRequestTest, WhatIsNotFollowedIsRefused) {
  ExpectRefused(
      "fuse_dev_do_read",
      {{"err = fuse_copy_one(cs, &req", "err = fuse_copy_one(0, &req",
        "it copies to a state, or as often, as is not followed"},
       {"  fuse_copy_finish(cs);\n  if (!q",
        "  while (ask()) fuse_copy_one(cs, &req->in.h, sizeof(req->in.h)), "
        "fuse_copy_one(cs, args->in_args[0].value, args->in_args[0].size);\n"
        "  if (!q",
        ""},
       {"  cs->req = req;\n", "  cs->req = req;\n  cs->skip_folio_copy = 1;\n",
        "the state may leave the pages out"}});
  EXPECT_THAT(
      Rows(absl::StrCat(kRead,
                        "long skip(struct queue *q, struct fuse_copy_state *c) "
                        "{ c->skip_folio_copy |= 1; "
                        "return fuse_dev_do_read(q, c, 9); }")),
      Contains(HasSubstr("the state may leave the pages out")));
}

TEST(ReadRequestTest, AStructThatIsNotAsItWasIsRefused) {
  std::vector<std::pair<std::string_view, std::string_view>> changes = {
      {"struct fuse_req *req; void *pg", "void *req; void *pg"},
      {"struct fuse_in_header h; } in;", "struct fuse_in_header head; } in;"},
      {"unsigned len, opcode;", "unsigned size, opcode;"},
      {"in_args[4];", "*in_args;"},
      {"struct fuse_in_arg { unsigned size;",
       "struct fuse_in_arg { unsigned bytes;"}};
  EXPECT_THAT(Rows("int fuse_copy_args(struct fuse_copy_state *cs) "
                   "{ return 0; }"),
              ElementsAre(HasSubstr("a parameter, is not as it was known")));
  for (const auto &[from, to] : changes) {
    std::string code(kRead);
    // What uses the field would not compile.
    code = With(code,
                "fuse_send_one(struct fuse_req *req) {\n"
                "  req->in.h.len = sizeof(struct fuse_in_header);\n",
                "fuse_send_one(struct fuse_req *req) {\n");
    code = With(code, "req->in.h.len;", "ask();");
    code = absl::StrReplaceAll(code, {{"req->in.h", "req->in"}});
    code = With(code, "{.opcode = 36, .len = sizeof(ih) + 8}", "{0}");
    code = With(code, "ih.len", "1");
    EXPECT_THAT(Rows(code, With(kTypes, from, to)),
                Contains(HasSubstr("is not as it was known")))
        << from;
  }
}

TEST(ReadRequestTest, AKernelWithNoneHasNoRow) {
  EXPECT_THAT(Rows("int nothing;"), IsEmpty());
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ReadRequestTest, ACopyToAnotherStateIsRefused) {
  ExpectRefused(
      "fuse_dev_do_read",
      {{"  err = fuse_copy_one(cs, &req->in.h, sizeof(req->in.h));\n",
        "  struct fuse_copy_state dummy = {0};\n"
        "  err = fuse_copy_one(&dummy, &req->in.h, sizeof(req->in.h));\n",
        "it copies to another state than its own"},
       {"  err = fuse_copy_one(cs, &req->in.h, sizeof(req->in.h));\n",
        "  err = fuse_copy_one(cs + 1, &req->in.h, sizeof(req->in.h));\n",
        "it copies to another state than its own"}});
}

}  // namespace
}  // namespace dcfs
